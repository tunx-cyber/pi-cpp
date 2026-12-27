"""Drive the real REPL through a PTY and a loopback Chat Completions server."""

from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import base64
import fcntl
import json
import os
import pty
import select
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time


def sse_frame(delta, finish=None):
    frame = json.dumps({"choices": [{"index": 0, "delta": delta, "finish_reason": finish}]})
    return f"data: {frame}\n\n".encode()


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
        self.server.model_requests += 1
        self.server.fetch_started.set()
        if not self.server.allow_models.wait(8):
            return
        try:
            self.reply(self.server.model_data, "application/json")
        except (BrokenPipeError, ConnectionResetError):
            pass  # The quit test deliberately closes the connection first.

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        last = request["messages"][-1]
        if last["content"] == "startup-test":
            delta = {"content": "used-" + request["model"]}
            self.reply(sse_frame(delta, "stop") + b"data: [DONE]\n\n", "text/event-stream")
            return
        if request["model"] == "vision-model":
            parts = last["content"]
            if (not isinstance(parts, list) or parts[-1]["type"] != "image_url" or
                    not parts[-1]["image_url"]["url"].startswith("data:image/png;base64,iVBOR")):
                self.send_error(400, "Expected a PNG image")
                return
            if sum(message["role"] == "user" for message in request["messages"]) == 1:
                body = b"".join(sse_frame({"content": f"<{i:02}>"}) for i in range(100))
                self.reply(body + sse_frame({}, "stop") + b"data: [DONE]\n\n", "text/event-stream")
                return
            # Keep the second response open while the user edits a draft and cancels.
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            self.wfile.write(sse_frame({"content": "image-start"}))
            self.wfile.flush()
            self.server.continue_image.wait(8)
            return
        if request["model"] != "model-second":
            self.send_error(400, "Wrong model")
            return
        if last["role"] == "user" and last["content"] == "first\nsecond\nthird":
            fn = {"name": "read", "arguments": json.dumps({"path": "note.txt"})}
            delta = {"tool_calls": [{"index": 0, "id": "call1", "type": "function", "function": fn}]}
            self.reply(sse_frame(delta, "tool_calls") + b"data: [DONE]\n\n", "text/event-stream")
        elif last["role"] == "tool" and last["content"].strip() == "local note":
            # Pause at the right margin until the client has edited a draft.
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            self.wfile.write(sse_frame({"content": "x" * 40}))
            self.wfile.flush()
            if self.server.continue_reply.wait(5):
                self.wfile.write(sse_frame({"content": "repl-ok"}, "stop") + b"data: [DONE]\n\n")
        else:
            self.send_error(400, "Unexpected user message or tool result")


def client_env(directory, server, model):
    env = {k: os.environ[k] for k in ("PATH", "UBSAN_OPTIONS", "ASAN_OPTIONS", "TSAN_OPTIONS")
           if k in os.environ}
    env.update(HOME=str(directory), TERM="xterm", PI_THEME="mono", PI_API_KEY="local-key",
               PI_MODEL=model, PI_BASE_URL=f"http://127.0.0.1:{server.server_port}/v1")
    return env


def run_repl(client, directory, server, check, model="", args=()):
    env = client_env(directory, server, model)
    master, tty = pty.openpty()
    pending = bytearray()

    def resize(rows, cols):
        fcntl.ioctl(tty, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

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
        resize(18, 80)
        original = termios.tcgetattr(tty)
        with subprocess.Popen([client, *args], cwd=directory, env=env,
                              stdin=tty, stdout=tty, stderr=tty) as proc:
            try:
                check(expect, resize, server)
                expect("\x1b[r", b"\x03")
                expect("\x1b[<u")
                if proc.wait(timeout=3) != 0 or termios.tcgetattr(tty) != original:
                    raise AssertionError("REPL failed to exit cleanly or restore the terminal")
            finally:
                if proc.poll() is None:
                    proc.kill()
    finally:
        server.allow_models.set()
        os.close(master)
        os.close(tty)


def check_interaction(expect, resize, server):
    def row_at(row):
        return f"\x1b[{row};1H\x1b[2K"

    expect("\x1b[1;17r")
    expect(row_at(18) + "[mem ")
    expect("pi> ")
    expect("/help", b"/")
    expect(row_at(18) + "[mem ")
    expect("pi> /")
    expect("pi> /model", b"\x1b[B\x1b[A\x1b[B\t")
    expect("model-second", b"\r")
    expect(row_at(18) + "[mem ")
    expect("已取消选择", b"\x1b")
    expect("model-second", b"/model\r")
    expect("model → model-second", b"\x1b[B\r")
    resize(12, 40)
    expect("\x1b[1;11r")
    # CSI-u Shift+Enter and Ctrl+J insert newlines. CR submits the prompt.
    expect(row_at(12) + "third", b"first\x1b[13;2usecond\x1b[106;5uthird")
    expect("[tool] read ...", b"\r")
    expect("[tool] read done")
    expect("x" * 40)
    expect("\x1b[12;")
    expect("pi> 写草稿", "写稿\x1b[D草".encode())
    server.continue_reply.set()
    expect("\nrepl-ok")
    expect("[model=model-second]")
    expect(row_at(12) + "[mem ")
    expect("pi> 写草稿")
    # Narrowing the terminal wraps whole Chinese characters above the bottom row.
    resize(10, 11)
    expect(row_at(10) + "pi> 写草稿")
    expect(row_at(9) + "pi> 写草稿", "\x1b[F中".encode())
    expect(row_at(10) + "中")


def check_images(expect, resize, server):
    expect("pi> ")
    expect("用法：/image <路径>", b"/image\r")
    expect("无法加载图片：note.txt", b"/image note.txt\r")
    expect("[model=vision-model]")
    expect("无法加载图片：pipe", b"/image pipe\r")
    expect("[model=vision-model]")
    expect("已加载图片", b"/image   one pixel.png\r")
    for i in range(100):
        expect(f"<{i:02}>")
    expect("[model=vision-model]")
    expect("上下文估算：1,300 tokens（2 条消息）", b"/context\r")
    try:
        expect("image-start", b"/image one pixel.png\r")
        expect("pi> draft", b"draft")
        expect("[aborted]", b"\x1b")
        expect("[model=vision-model]")
        expect("pi> draft")
    finally:
        server.continue_image.set()


def check_discovery(expect, resize, server):
    # The server cannot reply until the input and command loop are responsive.
    expect("pi> ")
    assert server.fetch_started.wait(3)
    expect("Memory:", b"/memory\r")
    expect("正在获取模型，请稍后重试", b"/compact\r")
    expect("模型就绪后自动发送", b"startup-test\r")
    expect("已取消自动发送", b"\x1b")
    expect("pi> startup-test")
    expect("模型就绪后自动发送", b"\r")
    server.allow_models.set()
    expect("模型：model-first")
    expect("used-model-first")
    expect("[model=model-first]")
    # Missing server usage falls back to two UTF-8 byte estimates, 3 + 4.
    expect("上下文估算：7 tokens（2 条消息）", b"/context\r")
    expect("每张图片约 1200 tokens")
    expect("model → model-second", b"\x10")  # Ctrl+P reuses the startup response.


def check_shared_request(expect, resize, server):
    expect("pi> ")
    assert server.fetch_started.wait(3)
    expect("pi> /model\r", b"/model\r")
    server.allow_models.set()
    expect("模型列表（3）")
    expect("已取消选择", b"\x1b")
    expect("model → model-second", b"/model model-second\r")


def check_override(expect, resize, server):
    expect("pi> ")
    assert server.fetch_started.wait(3)
    expect("model → deepseek-v4-flash", b"/model deepseek-v4-flash\r")
    server.allow_models.set()
    expect("used-deepseek-v4-flash", b"startup-test\r")
    expect("[model=deepseek-v4-flash]")


def check_resume(expect, resize, server):
    expect("模型：deepseek-v4-flash")
    expect("pi> ")


def check_failed_discovery(expect, resize, server):
    expect("pi> ")
    expect("模型就绪后自动发送", b"startup-test\r")
    server.allow_models.set()
    expect("无法获取默认模型")
    expect("pi> startup-test")


def check_quit_while_loading(expect, resize, server):
    expect("pi> ")
    assert server.fetch_started.wait(3)
    # The server remains blocked until the client has exited.


def test_startup(client, directory, server):
    (directory / ".env").touch()
    (directory / "CMakeLists.txt").touch()
    (directory / "note.txt").write_text("local note\n", encoding="utf-8")

    # An explicit model is authoritative, even if it isn't in the remote list.
    result = subprocess.run([client, "startup-test"], cwd=directory,
                            env=client_env(directory, server, "configured"),
                            capture_output=True, text=True, timeout=5, check=True)
    assert "used-configured" in result.stdout
    assert server.model_requests == 0

    run_repl(client, directory, server, check_interaction, "model-first")
    assert server.model_requests == 2  # Two explicit /model invocations only.

    (directory / "one pixel.png").write_bytes(base64.b64decode(
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII="))
    os.mkfifo(directory / "pipe")
    server.continue_image = threading.Event()
    run_repl(client, directory, server, check_images, "vision-model")

    server.model_data = b'{"data":[{"id":"non-chat-asr"},{"id":"model-first"},{"id":"model-second"}]}'
    for check in (check_discovery, check_shared_request, check_override):
        server.fetch_started.clear()
        server.allow_models.clear()
        before = server.model_requests
        run_repl(client, directory, server, check)
        assert server.model_requests == before + 1

    before = server.model_requests
    run_repl(client, directory, server, check_resume, args=("--resume",))
    assert server.model_requests == before

    server.model_data = b'{"data":[]}'
    server.allow_models.clear()
    run_repl(client, directory, server, check_failed_discovery)
    server.fetch_started.clear()
    server.allow_models.clear()
    run_repl(client, directory, server, check_quit_while_loading)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="pi-repl-") as tmp, HTTPServer(("127.0.0.1", 0), Endpoint) as server:
        server.continue_reply = threading.Event()
        server.model_requests = 0
        server.model_data = b'{"data":[{"id":"model-first"},{"id":"model-second"}]}'
        server.fetch_started = threading.Event()
        server.allow_models = threading.Event()
        server.allow_models.set()
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            test_startup(Path(sys.argv[1]).resolve(), Path(tmp), server)
        finally:
            server.shutdown()
            worker.join()
