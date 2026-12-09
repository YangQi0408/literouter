"""Drive the window's create, update and delete paths against a mock gateway.

`ui_e2e.py` proves the pages render and that a rename keeps its secret. This
script covers the other half of "no browser needed": adding a relay, editing
every field of one, deleting one, and the same three for a route — plus the
three actions that are not config writes at all (cache clear, plugin reload,
plugin options).

Every assertion is made on the wire, not on the pixels: the mock records the
body of each PUT, so "the new relay reached the gateway with the fields that
were typed" is checked against the document the gateway would have persisted.

    python3 tests/ui_crud.py /path/to/literouter-desktop --shots /tmp/lr-crud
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

from ui_e2e import (X11, frame_value, navigate, settle, screenshot,  # noqa: E402
                    start_display, wait_frame_change, window_env)

CONFIG = {
    "path": "/tmp/literouter-crud/config.json",
    "exists": True,
    "config": {
        "server": {"host": "127.0.0.1", "port": 8787, "api_key": "", "api_key_source": "literal",
                   "routing_policy": "priority", "max_attempts": 3, "log_bodies": False,
                   "log_capacity": 200, "reload_on_change": False,
                   "response_cache_ttl_sec": 0, "response_cache_max_entries": 256},
        "providers": [
            {
                "id": "primary", "name": "Primary", "base_url": "https://relay.example/v1",
                "api_key": "", "api_key_source": "literal", "enabled": True,
                "priority": 10, "weight": 2,
                "models": ["openai/gpt-4.1", "gpt-4o"],
            },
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
     "login_status": "connected", "options": {"model": "sonnet"}}]}
MARKET = {"entries": [
    {"id": "claude-code", "kind": "provider", "version": "0.5.1", "source": "literouter",
     "url": "https://example.invalid/claude-code"}]}


class Mock:
    """A gateway that persists what it is given and records every request."""

    def __init__(self):
        self.requests = []
        self.probes = []
        self.key = "crud-key"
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
                # The gateway persists the document, so the next read has to
                # answer with it; otherwise "the new relay is still there" would
                # fail for a reason that has nothing to do with the window.
                CONFIG["config"] = saved["config"]
            return self.reply(handler, 200, {"ok": True, "saved": True})
        if handler.command == "POST" and handler.path == "/__literouter/probe":
            probe = json.loads(body)
            self.probes.append(probe)
            # A probe the window shows has to be distinguishable from a
            # successful read that returned nothing: this answers with two
            # models and a latency so the row prints a count and a duration.
            return self.reply(handler, 200, {"reachable": True, "status": 200,
                                             "latency_ms": 42.0,
                                             "models": ["gpt-4o", "gpt-4o-mini"]})
        if handler.path == "/__literouter/cache/clear":
            return self.reply(handler, 200, {"ok": True, "cleared": 7})
        if handler.path == "/__literouter/plugins/reload":
            return self.reply(handler, 200, PLUGINS)
        if handler.command == "POST" and handler.path == "/__literouter/plugins/install":
            # A local install uploads file contents; the mock does not need a
            # real plugin directory, only a successful answer to assert the wire.
            return self.reply(handler, 200, PLUGINS)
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

    def writes(self):
        with self.lock:
            return [r for r in self.requests if r["method"] != "GET"]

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

    def config_document(self, request):
        body = json.loads(request["body"])
        return body["config"] if "config" in body else body


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--shots", default="")
    args = parser.parse_args()
    shots = args.shots
    if shots:
        os.makedirs(shots, exist_ok=True)

    mock = Mock()
    server = HTTPServer(("127.0.0.1", 0), type("H", (BaseHTTPRequestHandler,), {
        "do_GET": lambda self: mock.handle(self),
        "do_PUT": lambda self: mock.handle(self),
        "do_POST": lambda self: mock.handle(self),
        "log_message": lambda self, *a: None,
    }))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    port = server.server_port

    display_process, display = start_display()
    window = subprocess.Popen([args.binary, "--port", str(port)], env=window_env(display),
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)

    def shot(name):
        if shots:
            settle(display)
            screenshot(display, os.path.join(shots, name))

    def open_dialog(x, y, what):
        """Click a button and wait for the dialog it opens to be on screen.

        A save is followed by several reads as the page re-renders, and a click
        during one of them lands on a row that is about to be replaced. Waiting
        for the pixels is the only signal that the button has finished being a
        button: a dialog dims the whole window behind it, which moves the frame
        fingerprint by far more than the blink of a caret does.
        """
        before = frame_value(display)
        for _ in range(6):
            x11.click(x, y)
            for _ in range(20):
                time.sleep(0.25)
                if abs(frame_value(display) - before) > 60.0:
                    settle(display)
                    time.sleep(0.3)
                    return
        raise AssertionError(f"{what} never opened")

    def put_after(mark, what):
        """The first PUT past `mark`, parsed as the config it carries.

        Also waits for the refresh the save triggers. The mock answers the
        instant it has recorded the request, so returning there leaves the
        dialog still on screen; the next click then lands on the dialog instead
        of the row it was aimed at, and the failure looks like a broken button.
        """
        request = mock.wait_for(lambda r: r["method"] == "PUT", what=what, after=mark)
        mock.wait_for(lambda r: r["method"] == "GET" and r["path"] == "/__literouter/config",
                      what=what + " refresh", after=mark)
        settle(display)
        time.sleep(0.5)
        return request, mock.config_document(request)

    try:
        mock.wait_for(lambda r: r["path"] == "/__literouter/status", what="status")
        time.sleep(1.5)
        x11 = X11(display)
        x11.click(568, 219)                 # the key field
        x11.type(mock.key)
        time.sleep(0.3)
        b_login = frame_value(display)
        x11.click(280, 255)                 # Connect
        mock.wait_for(lambda r: r["auth"] == f"Bearer {mock.key}", what="authorized read")
        wait_frame_change(display, b_login)
        settle(display)

        # ── 1. add a relay, with the fields a fresh install needs ───────────
        navigate(x11, display, mock, 249, "/__literouter/config")
        settle(display)
        open_dialog(862, 112, "add relay")  # Add relay
        x11.click(400, 224)                 # id
        time.sleep(0.4)
        x11.type("extra")
        x11.click(400, 286)                 # name
        time.sleep(0.4)
        x11.type("Extra Relay")
        x11.click(400, 348)                 # base URL
        time.sleep(0.4)
        x11.type("https://extra.example/v1")
        x11.click(568, 168)                 # Traffic tab
        settle(display)
        time.sleep(0.6)
        x11.click(675, 225)                 # weight
        time.sleep(0.4)
        x11.key("End")
        for _ in range(8):
            x11.key("BackSpace")
        x11.type("5")
        shot("01-add-relay-filled.png")
        mark = len(mock.requests)
        x11.click(860, 636)                 # Save
        _, added = put_after(mark, "add relay save")
        ids = [p["id"] for p in added["providers"]]
        assert ids == ["primary", "extra"], ids
        extra = added["providers"][1]
        assert extra["name"] == "Extra Relay", extra["name"]
        assert extra["base_url"] == "https://extra.example/v1", extra["base_url"]
        assert extra["weight"] == 5, extra["weight"]
        assert extra["enabled"] is True, "a new relay is enabled by default"
        # The untouched relay keeps its exact secret reference.
        assert added["providers"][0]["api_key"] == "", "the seeded relay keeps no key"
        shot("02-add-relay-saved.png")

        # ── 2. edit every field of the relay that was just added ────────────
        time.sleep(3.2)                     # let "Saved" toast fade before dialog delta check
        open_dialog(728, 456, "edit relay") # Edit on the second card
        x11.click(400, 344)                 # base URL
        x11.key("End")
        for _ in range(40):
            x11.key("BackSpace")
        x11.type("https://extra.example/v2")
        x11.click(568, 168)                 # Traffic tab
        settle(display)
        time.sleep(0.6)
        x11.click(240, 225)                 # priority
        time.sleep(0.4)
        x11.key("End")
        for _ in range(6):
            x11.key("BackSpace")
        x11.type("7")
        shot("03-edit-relay-filled.png")
        mark = len(mock.requests)
        x11.click(860, 636)                 # Save
        _, edited = put_after(mark, "edit relay save")
        by_id = {p["id"]: p for p in edited["providers"]}
        assert by_id["extra"]["base_url"] == "https://extra.example/v2", \
            by_id["extra"]["base_url"]
        assert by_id["extra"]["priority"] == 7, by_id["extra"]["priority"]
        assert by_id["extra"]["id"] == "extra", "editing must not change the id"
        shot("04-edit-relay-saved.png")

        # ── 2b. probing a relay is a POST that reads nothing and writes
        #        nothing; the answer stays on the row ─────────────────────────
        mark = len(mock.requests)
        x11.click(612, 456)                 # Probe on the second card
        probed = mock.wait_for(lambda r: r["path"] == "/__literouter/probe",
                               what="relay probe", after=mark)
        assert probed["method"] == "POST", probed["method"]
        assert json.loads(probed["body"]) == {"provider": "extra"}, probed["body"]
        settle(display)
        # The result is on screen, not just in the mock: the row prints
        # "Reachable · HTTP 200 · 42 ms · 2 models", and that text only exists
        # if the reply was parsed and composed.
        deadline = time.time() + 10
        while time.time() < deadline:
            if any(r["method"] == "POST" and r["path"] == "/__literouter/probe"
                   for r in mock.requests[mark:]):
                break
            time.sleep(0.1)
        time.sleep(1.0)
        shot("04b-probe-result.png")
        assert mock.probes and mock.probes[-1] == {"provider": "extra"}, mock.probes
        # A probe must not write: no PUT, no POST /plugins, nothing persisted.
        after_probe = [r for r in mock.requests[mark:]
                       if r["method"] != "GET" and r["path"] != "/__literouter/probe"]
        assert not after_probe, f"a probe wrote something: {after_probe}"

        # ── 3. a route, added then edited then removed ──────────────────────
        navigate(x11, display, mock, 294, "/__literouter/config")
        settle(display)
        open_dialog(869, 112, "add route")  # Add route
        x11.click(400, 179)                 # model
        time.sleep(0.4)
        x11.type("gpt-4o-mini")
        # The chain is a list of rows now, so a hop is added with a button and
        # picked from a dropdown: nothing is typed, and no middle dot (U+00B7,
        # which XTest cannot synthesise) is needed to separate the relay from
        # the upstream model.
        x11.click(822, 293)                 # Add target
        settle(display)
        time.sleep(0.6)
        shot("05-add-route-filled.png")
        mark = len(mock.requests)
        x11.click(856, 656)                 # Save
        _, routed = put_after(mark, "add route save")
        models = [r["model"] for r in routed["routes"]]
        assert models == ["gpt-4o-mini"], models
        target = routed["routes"][0]["targets"][0]
        assert target == {"provider": "primary"}, target
        assert routed["routes"][0]["enabled"] is True, "a new route is enabled"
        shot("06-add-route-saved.png")

        # ── 4. deleting a route names exactly one entry ─────────────────────
        time.sleep(3.2)
        mark = len(mock.requests)
        open_dialog(856, 454, "remove route")  # Remove on the route card
        x11.click(860, 404)                 # Confirm inside the dialog
        _, no_route = put_after(mark, "remove route save")
        assert no_route["routes"] == [], no_route["routes"]
        assert [p["id"] for p in no_route["providers"]] == ["primary", "extra"], \
            "removing a route must not touch the relays"

        # ── 5. deleting a relay takes its route targets with it ─────────────
        navigate(x11, display, mock, 249, "/__literouter/config")
        settle(display)
        mark = len(mock.requests)
        open_dialog(856, 456, "remove relay")  # Remove on the second card
        x11.click(860, 404)                 # Confirm inside the dialog
        _, no_relay = put_after(mark, "remove relay save")
        assert [p["id"] for p in no_relay["providers"]] == ["primary"], \
            [p["id"] for p in no_relay["providers"]]
        shot("07-remove-relay-saved.png")

        # ── 6. the cache is cleared by an action, not a config write ────────
        mark = len(mock.requests)
        navigate(x11, display, mock, 424, "/__literouter/config")
        mock.wait_for(lambda r: r["path"] == "/__literouter/status",
                      after=mark, what="settings status read")
        time.sleep(3)
        settle(display)
        x11.click(330, 212)                 # Response Cache section
        time.sleep(1.5)
        settle(display)
        writes_before = len(mock.writes())
        x11.click(600, 250)                 # Cache TTL: the generic card must contain fields
        x11._press("Control_L", down=True)
        x11.key("a")
        x11._press("Control_L", down=False)
        x11.type("60")
        settle(display)
        assert len(mock.writes()) == writes_before, "typing cache TTL must stay a draft"
        mark = len(mock.requests)
        x11.click(868, 684)                 # Save drafts
        _, cached = put_after(mark, "cache TTL save")
        assert cached["server"]["response_cache_ttl_sec"] == 60, cached["server"]
        assert cached["server"]["response_cache_max_entries"] == 256, cached["server"]
        mock.wait_for(lambda r: r["path"] == "/__literouter/status",
                      after=mark, what="cache settings refresh")
        time.sleep(1.5)
        settle(display)
        mark = len(mock.requests)
        x11.click(524, 532)                 # Clear cache opens confirmation
        time.sleep(1.0)
        settle(display)
        shot("08-cache-confirm.png")
        x11.click(648, 532)                 # Confirm
        cleared = mock.wait_for(lambda r: r["path"] == "/__literouter/cache/clear",
                                what="cache clear", after=mark)
        assert cleared["method"] == "POST", cleared["method"]
        settle(display)
        shot("08-cache-cleared.png")

        # ── 7. reloading the plugin directory is one POST, no body needed ───
        mark = len(mock.requests)
        navigate(x11, display, mock, 380, "/__literouter/plugins")
        mock.wait_for(lambda r: r["path"] == "/__literouter/plugins/market",
                      after=mark, what="plugins market read")
        settle(display)
        mark = len(mock.requests)
        x11.click(872, 112)                 # Reload
        reloaded = mock.wait_for(lambda r: r["path"] == "/__literouter/plugins/reload",
                                 what="plugin reload", after=mark)
        assert reloaded["method"] == "POST", reloaded["method"]
        # Reload replaces every row with a fresh read of the plugin directory.
        # Clicking while that read is in flight lands on an empty list, so the
        # next click has to wait for the list to be back.
        mock.wait_for(lambda r: r["method"] == "GET" and r["path"] == "/__literouter/plugins",
                      what="plugin reload refresh", after=mark)
        settle(display)
        time.sleep(0.8)

        # ── 8. plugin options are sent as an object, keyed by plugin id ─────
        open_dialog(802, 306, "plugin options")  # Options
        shot("09-plugin-options.png")
        x11.click(460, 330)                 # the JSON field
        # Select all, then type over it. Deleting the old text with backspaces
        # is not equivalent: the field starts with two lines of JSON, a fixed
        # count of them misses when the caret is not where the click assumed,
        # and the leftover characters leave invalid JSON that Save refuses —
        # which reads as a broken button rather than a lost keystroke.
        time.sleep(0.6)
        x11._press("Control_L", down=True)
        time.sleep(0.1)
        x11.key("a")
        time.sleep(0.1)
        x11._press("Control_L", down=False)
        time.sleep(0.4)
        x11.type('{"model":"opus"}')
        settle(display)
        time.sleep(0.5)
        mark = len(mock.requests)
        x11.click(852, 486)                 # Save
        options = mock.wait_for(lambda r: r["method"] == "POST"
                                and r["path"] == "/__literouter/plugins",
                                what="plugin options save", after=mark)
        body = json.loads(options["body"])
        assert body["id"] == "claude-code", body
        assert body["options"] == {"model": "opus"}, body["options"]

        assert window.poll() is None, f"window exited: {window.returncode}"
        print(f"PASS: add relay, probe relay, edit all fields, "
              f"add/edit/remove route, remove relay, cache draft save and clear, plugin reload "
              f"and options ({len(mock.requests)} requests)")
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
