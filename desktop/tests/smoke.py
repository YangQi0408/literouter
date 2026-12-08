"""Exercise the native window against a private loopback fixture (requires a display)."""

import argparse
import json
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer


def exercise(binary, status, body):
    requested = threading.Event()
    paths = []

    class Fixture(BaseHTTPRequestHandler):
        def do_GET(self):
            paths.append(self.path)
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(body)
            requested.set()

        def log_message(self, *args):
            pass

    with HTTPServer(("127.0.0.1", 0), Fixture) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            with subprocess.Popen([binary, "--port", str(server.server_port)]) as window:
                try:
                    assert requested.wait(10), "window did not request status"
                    try:
                        window.wait(timeout=1)
                    except subprocess.TimeoutExpired:
                        pass
                    else:
                        raise AssertionError(f"window exited after HTTP {status}: {window.returncode}")
                    # The overview reads `/v1/models` beside `/status` so it can
                    # name the models a client may ask for. Anything else here
                    # would be a page fetching what it does not draw.
                    assert paths[0] == "/__literouter/status", paths
                    assert set(paths[1:]) <= {"/__literouter/v1/models"}, paths
                finally:
                    window.terminate()
        finally:
            server.shutdown()
            worker.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    args = parser.parse_args()
    for case, status, body in [
        ("overview", 200, json.dumps({"version": "test", "total_requests": 42,
         "active_requests": 0, "total_failure": 1, "latency_ms_avg": 12}).encode()),
        ("auth required", 401, b"{}"),
        ("invalid response", 200, b"invalid"),
    ]:
        exercise(args.binary, status, body)
        print(f"PASS: {case}")
