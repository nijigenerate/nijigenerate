"""Check a built njc against local MCP endpoints with and without sessions."""

import http.server
import json
import os
import subprocess
import sys
import threading


def check(executable, session_headers, expected):
    received = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            received.append((data["method"], self.headers.get_all("Mcp-Session-Id", [])))
            body = json.dumps({"jsonrpc": "2.0", "id": data["id"], "result": {}}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            if data["method"] == "initialize":
                for value in session_headers:
                    self.send_header("mCp-sEsSiOn-Id", value)
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    with http.server.HTTPServer(("127.0.0.1", 0), Handler) as server:
        worker = threading.Thread(target=server.serve_forever, args=(0.05,))
        worker.start()
        try:
            url = f"http://127.0.0.1:{server.server_port}/mcp"
            env = os.environ.copy()
            env.pop("NIJIGEN_MCP_BEARER", None)
            env.pop("NIJIGEN_MCP_URL", None)
            process = subprocess.run([executable, "--url", url, "rpc", "ping"], env=env,
                                     capture_output=True, timeout=10)
        finally:
            server.shutdown()
            worker.join()

    wanted = [("initialize", [])]
    if expected is not None:
        wanted.append(("ping", expected))
    if received != wanted or (process.returncode == 0) != (expected is not None):
        raise AssertionError(f"got {received}, expected {wanted}, exit {process.returncode}: {process.stderr!r}")


if __name__ == "__main__":
    check(sys.argv[1], ["Abc-012_xyz"], ["Abc-012_xyz"])
    check(sys.argv[1], [], [])
    check(sys.argv[1], ["duplicate", "other"], None)
    check(sys.argv[1], ["invalid session"], None)
    print("njc session checks passed")
