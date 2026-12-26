"""Drive the real REPL through a PTY and a loopback Chat Completions server."""

from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import json
import os
import pty
import select
import subprocess
import sys
import tempfile
import termios
import threading
import time


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, body, content_type):
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.reply(b'{"data":[{"id":"model-first"},{"id":"model-second"}]}', "application/json")

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        last = request["messages"][-1]
        if request["model"] != "model-second":
            self.send_error(400, "Wrong model")
            return
        if last["role"] == "user" and last["content"] == "first\nsecond\nthird":
            fn = {"name": "read", "arguments": json.dumps({"path": "note.txt"})}
            delta = {"tool_calls": [{"index": 0, "id": "call1", "type": "function", "function": fn}]}
            finish = "tool_calls"
        elif last["role"] == "tool" and last["content"].strip() == "local note":
            delta, finish = {"content": "repl-ok"}, "stop"
        else:
            self.send_error(400, "Unexpected user message or tool result")
            return
        frame = json.dumps({"choices": [{"index": 0, "delta": delta, "finish_reason": finish}]})
        self.reply(f"data: {frame}\n\ndata: [DONE]\n\n".encode(), "text/event-stream")


def run_repl(client, directory, port):
    (directory / ".env").touch()
    (directory / "CMakeLists.txt").touch()
    (directory / "note.txt").write_text("local note\n", encoding="utf-8")
    env = {k: os.environ[k] for k in ("PATH", "UBSAN_OPTIONS", "ASAN_OPTIONS", "TSAN_OPTIONS")
           if k in os.environ}
    env.update(HOME=str(directory), TERM="xterm", PI_THEME="mono", PI_API_KEY="local-key",
               PI_MODEL="model-first", PI_BASE_URL=f"http://127.0.0.1:{port}/v1")
    master, tty = pty.openpty()
    pending = bytearray()

    def expect(text, keys=b""):
        if keys:
            os.write(master, keys)
        marker = text.encode()
        deadline = time.monotonic() + 5
        while marker not in pending:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([master], [], [], remaining)[0]:
                raise AssertionError(f"Missing {text!r}, last output {pending[-400:]!r}")
            pending.extend(os.read(master, 8192))
        del pending[:pending.index(marker) + len(marker)]

    try:
        original = termios.tcgetattr(tty)
        with subprocess.Popen([client], cwd=directory, env=env,
                              stdin=tty, stdout=tty, stderr=tty) as proc:
            try:
                expect("pi> ")
                expect("/help", b"/")
                expect("pi> /model", b"\x1b[B\x1b[A\x1b[B\t")
                expect("model-second", b"\r")
                expect("已取消选择", b"\x1b")
                expect("model-second", b"/model\r")
                expect("model → model-second", b"\x1b[B\r")
                # CSI-u Shift+Enter and Ctrl+J insert newlines. CR submits the prompt.
                expect("[tool] read ...", b"first\x1b[13;2usecond\x1b[106;5uthird\r")
                expect("[tool] read done")
                expect("repl-ok")
                expect("[model=model-second]")
                os.write(master, b"\x03")
                if proc.wait(timeout=5) != 0 or termios.tcgetattr(tty) != original:
                    raise AssertionError("REPL failed to exit cleanly or restore the terminal")
            finally:
                if proc.poll() is None:
                    proc.kill()
    finally:
        os.close(master)
        os.close(tty)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="pi-repl-") as tmp, HTTPServer(("127.0.0.1", 0), Endpoint) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            run_repl(Path(sys.argv[1]).resolve(), Path(tmp), server.server_port)
        finally:
            server.shutdown()
            worker.join()
