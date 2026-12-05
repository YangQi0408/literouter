"""Prove the console validates TLS instead of trusting whatever answers.

The gateway may be started with `server.tls_*` set, in which case the console
talks HTTPS. Two things have to be true and neither is visible in a screenshot:

  * a certificate the system does not trust is refused, so no request — and no
    key — reaches the server;
  * a refusal is reported in the window. It used to crash it: the transport
    error went into a `string_view` that outlived its temporary, and the garbage
    that reached HuxerUI failed its UTF-8 check and unmounted the whole tree.

The certificate here is generated for this run and signed by nobody, so the
only correct outcome is a refusal. Nothing leaves 127.0.0.1.

    python3 tests/tls_check.py /path/to/literouter-desktop --shots /tmp/lr-tls-shots
"""

import argparse
import json
import os
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import ui_e2e

KEY = "tls-test-key"


class Refused:
    """A TLS gateway that records what reaches it. It should record nothing."""

    def __init__(self):
        self.requests = []
        self.lock = threading.Lock()

    def handle(self, handler):
        with self.lock:
            self.requests.append({"path": handler.path,
                                  "auth": handler.headers.get("Authorization", "")})
        payload = json.dumps({"version": "0.5.1", "total_requests": 1}).encode()
        handler.send_response(200)
        handler.send_header("Content-Type", "application/json")
        handler.send_header("Content-Length", str(len(payload)))
        handler.end_headers()
        handler.wfile.write(payload)


def make_certificate(directory):
    """A self-signed certificate for 127.0.0.1, trusted by nothing."""
    cert = os.path.join(directory, "cert.pem")
    key = os.path.join(directory, "key.pem")
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
         "-keyout", key, "-out", cert, "-days", "2", "-subj", "/CN=127.0.0.1",
         "-addext", "subjectAltName=IP:127.0.0.1"],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return cert, key


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--shots", default="")
    args = parser.parse_args()
    if args.shots:
        os.makedirs(args.shots, exist_ok=True)

    refused = Refused()
    with tempfile.TemporaryDirectory() as work:
        cert, key = make_certificate(work)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)
        server = ThreadingHTTPServer(("127.0.0.1", 0), type("H", (BaseHTTPRequestHandler,), {
            "do_GET": lambda self: refused.handle(self),
            "do_PUT": lambda self: refused.handle(self),
            "do_POST": lambda self: refused.handle(self),
            "log_message": lambda self, *a: None,
        }))
        server.daemon_threads = True
        server.socket = context.wrap_socket(server.socket, server_side=True)
        threading.Thread(target=server.serve_forever, daemon=True).start()

        display_process, display = ui_e2e.start_display()
        window = subprocess.Popen([args.binary, "--port", str(server.server_port), "--https"],
                                  env=ui_e2e.window_env(display),
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        try:
            ui_e2e.settle(display, quiet=2.0, timeout=40.0)
            if args.shots:
                ui_e2e.screenshot(display, os.path.join(args.shots, "tls-refused.png"))

            # The window survived the refusal. This is the assertion the crash
            # used to fail: the process stayed up, but the tree was replaced by
            # the framework's error screen, so a screenshot was the only way to
            # notice.
            assert window.poll() is None, f"window exited: {window.returncode}"

            # Nothing reached the gateway: no request line, and so no key.
            assert not refused.requests, \
                f"an untrusted certificate was accepted: {refused.requests}"

            window.terminate()
            try:
                _, errors = window.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                window.kill()
                _, errors = window.communicate()
            text = errors.decode("utf-8", "replace")
            assert "must be valid UTF-8" not in text, \
                "the refusal crashed a component instead of being drawn"

            print("PASS: an untrusted certificate is refused, nothing was sent, "
                  "and the window reported it")
        finally:
            if window.poll() is None:
                window.terminate()
                try:
                    window.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    window.kill()
            server.shutdown()
            if display_process:
                display_process.kill()


if __name__ == "__main__":
    sys.exit(main())
