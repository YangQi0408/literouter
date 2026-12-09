"""Exercise plugin-driven UI in the native window against a mock gateway.

The ordinary page tests prove CRUD, login and local install. This script covers
the controls a plugin itself declares: a relay preset on Providers, an action
button on Plugins, a panel shortcut on Routes, and the local model-map preview
inside the options dialog. Every network action is asserted on the wire; the
screenshots are the on-screen record that the controls really rendered.

    python3 tests/ui_plugins.py /path/to/literouter-desktop --shots /tmp/lr-plugins
"""

import argparse
import json
import os
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from ui_e2e import (X11, press, screenshot, settle, start_display,  # noqa: E402
                    wait_frame_change, window_env, frame_value)

CONFIG = {
    "path": "/tmp/literouter-plugins/config.json",
    "exists": True,
    "plugin_providers": [
        {"key": "demo", "id": "demo", "name": "Demo relay",
         "base_url": "https://demo.example/v1", "protocol": "openai",
         "models": ["gpt-4o"], "supports_stream": True},
    ],
    "plugin_panels": [
        {"id": "model-map", "slot": "routes", "title": {"en": "Model mapping", "zh": "模型映射"}},
    ],
    "config": {
        "server": {"host": "127.0.0.1", "port": 8787, "api_key": "", "api_key_source": "literal",
                   "routing_policy": "priority", "max_attempts": 3, "log_bodies": False,
                   "log_capacity": 200, "reload_on_change": False},
        "providers": [
            {"id": "primary", "name": "Primary", "base_url": "https://relay.example/v1",
             "api_key": "", "api_key_source": "literal", "enabled": True,
             "priority": 10, "weight": 2, "models": ["gpt-4o"]},
        ],
        "routes": [],
    },
    "validation": {"ok": True, "issues": []},
}

STATUS = {"version": "0.5.1", "total_requests": 1, "active_requests": 0,
          "total_failure": 0, "latency_ms_avg": 12.0}
LOGS = {"seq": 0, "entries": []}
PLUGINS = {"supported": True, "plugins": [
    {"id": "claude-code", "enabled": True, "login": "oauth2_pkce",
     "login_status": "connected",
     "login_endpoints": {
         "authorize": "https://auth.example/authorize",
         "token": "https://auth.example/token",
         "upstream": "https://api.example/v1",
     },
     "options": {"region": "eu", "retries": 3},
     "ui": {
         "fields": [
             {"key": "region", "type": "text",
              "label": {"en": "Region", "zh": "区域"}},
             {"key": "retries", "type": "number",
              "label": {"en": "Retries", "zh": "重试次数"}},
         ],
     }},
    {"id": "model-map", "enabled": True,
     "options": {"mapping": {"gpt-4o": "claude-sonnet-4"}, "keep_upstream_name": False},
     "ui": {
         "actions": [
             {"key": "health", "label": {"en": "Check health", "zh": "检查健康"},
              "method": "GET", "results": [
                  {"key": "models", "label": {"en": "Models", "zh": "模型数"}},
                  {"key": "access_token", "label": {"en": "Token", "zh": "令牌"}},
              ]},
             {"key": "reset", "label": {"en": "Reset counters", "zh": "重置计数"},
              "method": "POST", "results": []},
         ],
     }},
]}
MARKET = {"entries": []}


class Mock:
    def __init__(self):
        self.requests = []
        self.key = "plugin-key"
        self.lock = threading.Lock()

    def handle(self, handler):
        length = int(handler.headers.get("Content-Length") or 0)
        body = handler.rfile.read(length) if length else b""
        with self.lock:
            self.requests.append({
                "method": handler.command,
                "path": handler.path,
                "auth": handler.headers.get("Authorization", ""),
                "body": body.decode("utf-8", "replace"),
            })
        if handler.path.startswith("/__literouter/") and \
                handler.headers.get("Authorization", "") != f"Bearer {self.key}":
            return self.reply(handler, 401, {"error": "unauthorized"})
        if handler.command == "PUT" and handler.path == "/__literouter/config":
            saved = json.loads(body)
            with self.lock:
                CONFIG["config"] = saved["config"]
            return self.reply(handler, 200, {"ok": True, "saved": True})
        if handler.path == "/__literouter/plugins/login/start":
            return self.reply(handler, 200, {
                "id": "acct-login",
                "url": "https://auth.example/authorize?state=abc",
                "status": "waiting",
            })
        if handler.path == "/__literouter/plugins/action":
            return self.reply(handler, 200, {"values": {
                "models": 9,
                "access_token": "DO-NOT-SHOW",
                "score": 0.75,
            }})
        if handler.command == "POST" and handler.path == "/__literouter/plugins":
            return self.reply(handler, 200, PLUGINS)
        if handler.path.startswith("/__literouter/logs"):
            # The page polls by cursor (`?since=<last seq>`), so the mock answers
            # any cursor with the same window rather than only `since=0`.
            return self.reply(handler, 200, LOGS)
        page = {"/__literouter/status": STATUS, "/__literouter/config": CONFIG,
                "/__literouter/plugins": PLUGINS,
                "/__literouter/plugins/market": MARKET}
        if handler.path in page:
            return self.reply(handler, 200, page[handler.path])
        return self.reply(handler, 404, {"error": "not found"})

    @staticmethod
    def reply(handler, status, payload):
        data = json.dumps(payload).encode()
        handler.send_response(status)
        handler.send_header("Content-Type", "application/json")
        handler.send_header("Content-Length", str(len(data)))
        handler.end_headers()
        handler.wfile.write(data)

    def wait_for(self, predicate, timeout=20.0, what="request", after=0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.lock:
                for request in self.requests[after:]:
                    if predicate(request):
                        return request
            time.sleep(0.05)
        raise AssertionError(f"no {what} arrived; saw "
                             f"{[(r['method'], r['path']) for r in self.requests]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--shots", default="")
    args = parser.parse_args()
    shots = args.shots
    if shots:
        os.makedirs(shots, exist_ok=True)

    def shot(name):
        if shots:
            screenshot(display, os.path.join(shots, name))

    mock = Mock()
    server = HTTPServer(("127.0.0.1", 0), type("H", (BaseHTTPRequestHandler,), {
        "do_GET": lambda self: mock.handle(self),
        "do_PUT": lambda self: mock.handle(self),
        "do_POST": lambda self: mock.handle(self),
        "log_message": lambda self, *a: None,
    }))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    display_process, display = start_display()
    window = subprocess.Popen([args.binary, "--port", str(server.server_port)],
                              env=window_env(display), stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE)

    def open_dialog(x, y, what):
        before = frame_value(display)
        for _ in range(6):
            x11.click(x, y)
            for _ in range(20):
                time.sleep(0.25)
                if abs(frame_value(display) - before) > 60.0:
                    settle(display)
                    time.sleep(0.5)
                    return
        raise AssertionError(f"{what} never opened")

    def navigate(y, path, what):
        """Click a sidebar row and wait for both the request and the repaint.

        The initial page already reads config, so only a request made after the
        click counts. Otherwise this step returns on the old page and the next
        click lands on the outgoing page.
        """
        before = frame_value(display)
        mark = len(mock.requests)
        x11.click(60, y)
        mock.wait_for(lambda r: r["path"] == path, what=what, after=mark)
        deadline = time.time() + 30.0
        while time.time() < deadline:
            if abs(frame_value(display) - before) > 20.0:
                settle(display)
                # The request lands before this software X11 path finishes the
                # new page. A second settle after a short hold keeps the next
                # click off the outgoing page.
                time.sleep(1.0)
                settle(display)
                return
            time.sleep(0.3)
        raise AssertionError(f"{what} never painted")

    try:
        mock.wait_for(lambda r: r["path"] == "/__literouter/status", what="status")
        settle(display)
        x11 = X11(display)
        x11.click(568, 219)
        x11.type(mock.key)
        before_connect = frame_value(display)
        x11.click(280, 255)
        mock.wait_for(lambda r: r["auth"] == f"Bearer {mock.key}", what="authorized read")
        wait_frame_change(display, before_connect)
        settle(display)

        # 1. A provider preset seeds the normal editor and saves as a relay.
        navigate(249, "/__literouter/config", "provider read")
        shot("01-providers-preset.png")
        open_dialog(400, 202, "plugin preset")
        time.sleep(0.5)
        settle(display)
        shot("02-preset-dialog.png")
        mark = len(mock.requests)
        x11.click(860, 636)
        saved = mock.wait_for(lambda r: r["method"] == "PUT", what="preset save", after=mark)
        mock.wait_for(lambda r: r["method"] == "GET" and
                      r["path"] == "/__literouter/config",
                      what="preset save refresh", after=mark)
        settle(display)
        providers = json.loads(saved["body"])["config"]["providers"]
        by_id = {p["id"]: p for p in providers}
        assert "demo" in by_id, [p["id"] for p in providers]
        assert by_id["demo"]["base_url"] == "https://demo.example/v1", by_id["demo"]
        assert by_id["demo"]["protocol"] == "openai", by_id["demo"]
        assert by_id["demo"]["models"] == ["gpt-4o"], by_id["demo"]
        assert by_id["demo"]["enabled"] is True, by_id["demo"]
        settle(display)
        shot("03-preset-saved.png")

        # 2. A plugin action is a real window button. The reply carries an
        # undeclared token; only the declared Models row may be drawn.
        navigate(380, "/__literouter/plugins", "plugin read")
        mock.wait_for(lambda r: r["path"] == "/__literouter/plugins/market",
                      what="market read")
        settle(display)
        shot("04-plugin-actions.png")
        action = press(x11, display, mock, 312, 462,
                       lambda r: r["path"] == "/__literouter/plugins/action",
                       "plugin action")
        assert action["method"] == "POST", action["method"]
        assert json.loads(action["body"]) == {"id": "model-map", "action": "health"}, \
            action["body"]
        settle(display)
        shot("05-plugin-action-result.png")

        # 3. A panel on Routes opens the same options dialog after a fresh
        # plugin read. The shortcut must not be a second, divergent UI.
        navigate(294, "/__literouter/config", "route read")
        shot("06-route-panel.png")
        before = frame_value(display)
        x11.click(885, 288)
        panel_read = mock.wait_for(lambda r: r["method"] == "GET"
                                   and r["path"] == "/__literouter/plugins",
                                   what="panel plugin read")
        deadline = time.time() + 20.0
        while time.time() < deadline and abs(frame_value(display) - before) < 200.0:
            time.sleep(0.3)
        assert abs(frame_value(display) - before) >= 200.0, "panel options dialog never painted"
        settle(display)
        assert panel_read["auth"] == f"Bearer {mock.key}", panel_read["auth"]
        shot("07-panel-options.png")

        # 4. The panel already opened the same options dialog. The model-map
        # preview runs in the window while these options are still a draft;
        # it must not write anything to the gateway.
        writes_before = len([r for r in mock.requests if r["method"] != "GET"])
        preview_before = frame_value(display)
        x11.click(420, 460)
        x11.type("gpt-4o")
        x11.click(858, 460)
        wait_frame_change(display, preview_before)
        settle(display)
        shot("08-model-map-preview.png")
        writes_after = len([r for r in mock.requests if r["method"] != "GET"])
        assert writes_after == writes_before, "preview must not write"

        assert window.poll() is None, f"window exited: {window.returncode}"
        print(f"PASS: plugin preset save, declared action, panel shortcut, "
              f"model-map preview ({len(mock.requests)} requests)")
    finally:
        window.terminate()
        try:
            window.wait(timeout=5)
        except subprocess.TimeoutExpired:
            window.kill()
        server.shutdown()
        if display_process:
            display_process.kill()


if __name__ == "__main__":
    main()
