"""Run picpp against a fixed, loopback-only teaching server. Requires Python 3.8+."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import time


def frame(delta, finish=None):
    choice = {"index": 0, "delta": delta, "finish_reason": finish}
    payload = json.dumps({"choices": [choice]}, ensure_ascii=False)
    return f"data: {payload}\n\n".encode("utf-8")


class Lesson(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass  # Keep the REPL display intact. Print the trace after exit.

    def reply(self, content_type, parts):
        try:
            self.send_response(200)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(sum(map(len, parts))))
            self.end_headers()
            for index, part in enumerate(parts):
                if index:
                    time.sleep(0.2)
                self.wfile.write(part)
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            return  # The reader cancelled the request.

    def do_GET(self):
        if self.path != "/v1/models":
            return self.send_error(404)
        self.server.trace.append(f"GET  {self.path}")
        time.sleep(5)  # Give the reader time to type before model discovery finishes.
        self.reply("application/json", [b'{"data":[{"id":"classroom"}]}'])

    def do_POST(self):
        if self.path != "/v1/chat/completions":
            return self.send_error(404)
        body = self.rfile.read(int(self.headers["Content-Length"]))
        last = json.loads(body)["messages"][-1]
        role = last["role"]
        self.server.trace.append(f"POST {self.path}  last.role={role}")
        if role == "user" and last["content"] == "read":
            function = {"name": "read", "arguments": '{"path":"note.txt"}'}
            call = {"index": 0, "id": "lesson-read", "type": "function", "function": function}
            parts = [frame({"tool_calls": [call]}, "tool_calls")]
        elif role == "tool":
            found = last["content"].strip() == "local note"
            parts = [frame({"content": "local " if found else "unexpected "}),
                     frame({"content": "note" if found else "result"}, "stop")]
        else:
            parts = [frame({"content": word}) for word in ("你", "好", "，", "同", "学")]
            parts.append(frame({"content": "！"}, "stop"))
        self.reply("text/event-stream", parts + [b"data: [DONE]\n\n"])


def show_history(root):
    for path in sorted((root / ".pi-cpp/agent/sessions").rglob("*.jsonl")):
        print("\n会话记录（用行号代替 ID，省略正文）")
        lines = {}
        with path.open(encoding="utf-8") as history:
            for number, line in enumerate(history, 1):
                entry = json.loads(line)
                parent = lines.get(entry.get("parentId"), "-")
                lines[entry["id"]] = number
                role = entry.get("message", {}).get("role", "")
                print(f"{number}  parent={parent}  {entry['type']} {role}".rstrip())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("client", type=Path, help="编译好的 picpp 路径")
    parser.add_argument("--repl", action="store_true", help="在当前终端交互")
    parser.add_argument("--discover", action="store_true", help="模拟模型列表延迟 5 秒")
    parser.add_argument("--history", action="store_true", help="退出后查看临时会话的记录类型")
    args = parser.parse_args()
    client = args.client.resolve(strict=True)
    with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Lesson) as server:
        root = Path(tmp)
        (root / ".env").touch()  # Stop the client's search for a parent .env here.
        (root / "CMakeLists.txt").touch()  # Mark this directory as the tool workspace.
        (root / "note.txt").write_text("local note\n", encoding="utf-8")
        env = {"PATH": os.defpath, "HOME": tmp, "TERM": os.environ.get("TERM", "xterm"),
               "PI_BASE_URL": f"http://127.0.0.1:{server.server_port}/v1",
               "PI_API_KEY": "local-only", "PI_THEME": "mono"}
        if not args.discover:
            env["PI_MODEL"] = "classroom"
        server.trace = []
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        try:
            command = [str(client)] + ([] if args.repl else ["read"])
            result = subprocess.run(command, cwd=root, env=env)
        finally:
            server.shutdown()
            worker.join()
        print("\n本机收到的请求（按到达顺序）")
        print(*server.trace, sep="\n")
        if args.history:
            show_history(root)
        return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
