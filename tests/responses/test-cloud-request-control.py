"""Offline libcurl cancellation/deadline regression (Linux, C++17, pkg-config).

Run with python3 tests/responses/test-cloud-request-control.py.
No real provider calls or credentials.
"""
import http.server
from pathlib import Path
import shlex
import subprocess
import tempfile
import threading
import time


class Fixture(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.requests.append(self.path)
        if self.path == "/stall":
            time.sleep(4)
        self.send_response(200)
        self.end_headers()
        try:
            self.wfile.write(b"ok")
        except (BrokenPipeError, ConnectionResetError):
            pass

    def log_message(self, *_):
        pass


root = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "control"
    flags = shlex.split(subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "libcurl"], text=True))
    subprocess.run(["c++", "-std=c++17", "-pthread", "-Wall", "-Wextra", "-Werror",
                    str(root / "tests/responses/cloud-request-control.cpp"),
                    str(root / "src/translation/cloud-translation/curl-helper.cpp"),
                    "-o", str(binary), *flags], check=True)
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server:
        server.requests = []
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        url = f"http://127.0.0.1:{server.server_port}"
        try:
            for mode, endpoint in [
                ("success", "/ok"), ("pre-cancelled", "/no-request"),
                ("expired", "/no-request"), ("timeout", "/stall"), ("cancel", "/stall")
            ]:
                subprocess.run([str(binary), mode, url + endpoint], check=True, timeout=6)
            assert server.requests == ["/ok", "/stall", "/stall"], server.requests
        finally:
            server.shutdown()
            worker.join()
