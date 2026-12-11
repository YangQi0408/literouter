"""Drive the native window against a mock gateway and assert the traffic it makes.

This is the half a pure-function test cannot reach: which request the window
sends when a person clicks, and whether a save carries what the gateway needs.
The mock is the observation point — it records method, path, headers and body,
so "renaming a relay keeps its key" is checked on the wire, not inferred.

Everything is private: a random port, a temporary X display, and a mock that
never leaves 127.0.0.1. No real gateway, no upstream, no credentials.

    python3 tests/ui_e2e.py /path/to/literouter-desktop --shots /tmp/lr-shots

Requires a display server (Xwayland is started when DISPLAY is unset) and
libXtst for synthetic input.
"""

import argparse
import ctypes
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

# ── the mock gateway ────────────────────────────────────────────────────────

CONFIG = {
    "path": "/tmp/literouter-e2e/config.json",
    "exists": True,
    "config": {
        "server": {"host": "127.0.0.1", "port": 8787, "api_key": "", "api_key_source": "literal",
                   "routing_policy": "priority", "max_attempts": 3, "log_bodies": False,
                   "log_capacity": 200, "reload_on_change": False},
        "providers": [
            {
                "id": "primary", "name": "Primary", "base_url": "https://relay.example/v1",
                "api_key": "", "api_key_source": "literal", "enabled": True,
                "priority": 10, "weight": 2,
                "models": ["openai/gpt-4.1", "gpt-4o", "anthropic/claude_sonnet_4"],
            },
            {
                "id": "backup", "name": "Backup", "base_url": "https://backup.example/v1",
                "api_key": "${BACKUP_KEY}", "api_key_source": "env", "enabled": True,
                "priority": 20, "weight": 1, "models": ["gpt-4o", "claude-sonnet-4"],
            },
        ],
        "routes": [],
    },
    "validation": {"ok": True, "issues": []},
}

# The overview is deliberately full: the old console's trend, relay health and
# model table all come from this one document. A sparse mock cannot prove that
# those panels render; it can only prove that the key prompt went away.
STATUS = {"version": "0.5.1", "running": True, "uptime_sec": 3723,
          "total_requests": 12, "total_success": 11, "total_failure": 1,
          "active_requests": 0, "bytes_out": 204800,
          "tokens_prompt": 1200, "tokens_completion": 300,
          "latency_ms_avg": 84.5, "cost_usd": 0.0123,
          "breakers_open": 1, "traffic_bucket_sec": 3600,
          "cache_enabled": True, "cache_hits": 4, "cache_entries": 7,
          "hourly": [
              {"hour_unix": 1, "bucket_sec": 3600, "requests": 3, "successes": 3,
               "failures": 0, "bytes_out": 4096, "cost_usd": 0.001},
              {"hour_unix": 2, "bucket_sec": 3600, "requests": 5, "successes": 4,
               "failures": 1, "bytes_out": 10240, "cost_usd": 0.002},
              {"hour_unix": 3, "bucket_sec": 3600, "requests": 4, "successes": 4,
               "failures": 0, "bytes_out": 8192, "cost_usd": 0.003},
          ],
          "model_stats": [
              {"model": "gpt-4o", "requests": 8, "successes": 7, "failures": 1,
               "tokens_prompt": 800, "tokens_completion": 200, "cost_usd": 0.01,
               "latency_ms_avg": 62.0, "last_used_unix": 1},
              {"model": "claude-sonnet-4", "requests": 4, "successes": 4, "failures": 0,
               "tokens_prompt": 400, "tokens_completion": 100, "cost_usd": 0.0023,
               "latency_ms_avg": 120.0, "last_used_unix": 2},
          ],
          "providers": [
              {"provider": "primary", "requests": 7, "successes": 7,
               "failures": 0, "latency_ms_avg": 41.0},
              {"provider": "backup", "requests": 5, "successes": 4,
               "failures": 1, "latency_ms_avg": 130.0},
          ],
          "health": [
              {"provider": "backup", "state": "open", "last_error": "upstream refused"},
          ]}
LOGS = {"seq": 3, "entries": [
    {"time": "10:00:01", "kind": "chat", "model": "gpt-4o", "provider": "primary",
     "status": "200", "level": "info", "message": "ok", "request_id": "r1",
     "cache_status": "hit", "latency_ms": 12.5, "prompt_tokens": 10, "completion_tokens": 5},
    {"time": "10:00:02", "kind": "chat", "model": "claude-sonnet-4", "provider": "backup",
     "status": "502", "level": "error", "message": "upstream refused", "failover": True},
    {"time": "10:00:03", "kind": "system", "level": "warn", "message": "config reloaded"}]}
PLUGINS = {"supported": True, "plugins": [
    {"id": "claude-code", "enabled": True, "login": "oauth2_pkce", "login_status": "connected",
     "version": "0.5.1", "source": "literouter", "official": True, "auto_update": "",
     "auto_update_effective": True, "pinned": False, "latest_version": "0.6.0",
     "update_available": True}]}
MARKET = {"entries": [
    {"id": "claude-code", "kind": "provider", "version": "0.5.1", "source": "literouter",
     "url": "https://example.invalid/claude-code"},
    {"id": "model-map", "kind": "middleware", "version": "1.0.0", "source": "magpie-community",
     "url": "https://example.invalid/model-map"}]}
LOGIN = {"id": "s1", "url": "https://auth.example.invalid/authorize?x=1",
         "redirect_uri": "http://127.0.0.1:1/cb", "status": "pending"}


class Mock:
    """A gateway that answers the admin API and records every request."""

    def __init__(self):
        self.requests = []
        self.key = "test-key"
        self.lock = threading.Lock()
        self.saved = None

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
        auth = handler.headers.get("Authorization", "")
        if handler.path.startswith("/__literouter/") and auth != f"Bearer {self.key}":
            return self.reply(handler, 401, {"error": "unauthorized"})
        if handler.command == "PUT" and handler.path == "/__literouter/config":
            saved = json.loads(body)
            with self.lock:
                self.saved = saved
                # The gateway persists what it is given, so the next GET has to
                # answer with it. Without this the mock is a gateway that
                # forgets, and "a rename survives the next save" would fail for
                # a reason that has nothing to do with the window.
                CONFIG["config"] = saved["config"]
            return self.reply(handler, 200, {"ok": True, "saved": True})
        if handler.path == "/__literouter/plugins/market/install":
            return self.reply(handler, 201, PLUGINS)
        if handler.path == "/__literouter/plugins/check-updates":
            return self.reply(handler, 200, {"checked": [], "updated": [], "errors": [],
                                             "plugins": PLUGINS["plugins"]})
        if handler.path == "/__literouter/plugins/update":
            return self.reply(handler, 200, PLUGINS)
        if handler.path == "/__literouter/plugins/remove":
            return self.reply(handler, 200, {"supported": True, "plugins": []})
        if handler.path == "/__literouter/plugins/login/start":
            return self.reply(handler, 200, LOGIN)
        if handler.path == "/__literouter/plugins/login/cancel":
            return self.reply(handler, 200, {"status": "signed_out"})
        if handler.path == "/__literouter/plugins/login/complete":
            return self.reply(handler, 200, {"status": "connected"})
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

    def index_of(self, predicate):
        """The position of the first matching request, or -1.

        Used to start a `wait_for` after a save that already happened.
        """
        with self.lock:
            for position, request in enumerate(self.requests):
                if predicate(request):
                    return position
        return -1

    def quiet(self, seconds=1.0, timeout=15.0):
        """The number of requests once no new one has arrived for `seconds`.

        A save triggers a refresh, so "nothing was written" cannot be asserted
        from a count taken the instant a dialog is dismissed — the previous
        action's own read may still be in flight.
        """
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.lock:
                count = len(self.requests)
            time.sleep(seconds)
            with self.lock:
                if len(self.requests) == count:
                    return count
        raise AssertionError("requests never went quiet")

    def wait_for(self, predicate, timeout=15.0, what="request", after=0):
        """The first request past `after` that matches.

        `after` matters when a test saves twice: without it, waiting for "a PUT"
        returns the first one and every assertion is made against the wrong body.
        """
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.lock:
                for request in self.requests[after:]:
                    if predicate(request):
                        return request
            time.sleep(0.05)
        raise AssertionError(f"no {what} arrived; saw {[r['path'] for r in self.requests]}")


# ── synthetic input ─────────────────────────────────────────────────────────

class XWindowAttributes(ctypes.Structure):
    """The Xlib structure, so `width`/`height` are read by name and not by a
    guessed offset into a long array."""

    _fields_ = [
        ("x", ctypes.c_int), ("y", ctypes.c_int),
        ("width", ctypes.c_int), ("height", ctypes.c_int),
        ("border_width", ctypes.c_int), ("depth", ctypes.c_int),
        ("visual", ctypes.c_void_p), ("root", ctypes.c_ulong),
        ("class", ctypes.c_int), ("bit_gravity", ctypes.c_int),
        ("win_gravity", ctypes.c_int), ("backing_store", ctypes.c_int),
        ("backing_planes", ctypes.c_ulong), ("backing_pixel", ctypes.c_ulong),
        ("save_under", ctypes.c_int), ("colormap", ctypes.c_ulong),
        ("map_installed", ctypes.c_int), ("map_state", ctypes.c_int),
        ("all_event_masks", ctypes.c_long), ("your_event_mask", ctypes.c_long),
        ("do_not_propagate_mask", ctypes.c_long), ("override_redirect", ctypes.c_int),
        ("screen", ctypes.c_void_p),
    ]


# display -> the app's own X window id, filled in by `X11.__init__`.
_APP_WINDOWS = {}


class X11:
    """Click and type through XTest, in coordinates relative to the app window.

    The window is located by name rather than assumed at 0,0: the operator's
    session may place it anywhere, and a click that lands in a terminal is a
    false pass waiting to happen.
    """

    def __init__(self, display, title="literouter"):
        self.xlib = ctypes.CDLL("libX11.so.6")
        self.xtst = ctypes.CDLL("libXtst.so.6")
        self.xlib.XOpenDisplay.restype = ctypes.c_void_p
        self.display = self.xlib.XOpenDisplay(display.encode())
        if not self.display:
            raise RuntimeError(f"cannot open display {display}")
        self.xlib.XStringToKeysym.restype = ctypes.c_ulong
        self.xlib.XKeysymToKeycode.restype = ctypes.c_ubyte
        self.xlib.XFlush.argtypes = [ctypes.c_void_p]
        self.xlib.XDefaultRootWindow.restype = ctypes.c_ulong
        self.window, self.origin = self._find(title)
        # The root is not the window: Xwayland scales the app into the space it
        # reports, so a coordinate read off a screenshot has to be converted back
        # before it means anything to XTest.
        attributes = XWindowAttributes()
        self.xlib.XGetWindowAttributes(self._display(), ctypes.c_ulong(self.window),
                                       ctypes.byref(attributes))
        self.size = (attributes.width, attributes.height)
        # No window manager runs on this display, so no one else sets focus and
        # key events would land on whatever the pointer happens to be over.
        self.xlib.XSetInputFocus(self._display(), ctypes.c_ulong(self.window), 2, 0)
        self.xlib.XFlush(self._display())
        time.sleep(0.3)
        # Remember the window for `screenshot`/`frame_mean`: on this private
        # display the root window keeps the pixels it had when the app was
        # mapped, so capturing the root returns a stale picture and every
        # "did the screen change?" assertion reads the past.
        _APP_WINDOWS[display] = self.window

    def _display(self):
        return ctypes.c_void_p(self.display)

    def _find(self, title, timeout=15.0):
        """The top-level window whose name is `title`, as (x, y) on the root."""
        root = self.xlib.XDefaultRootWindow(self._display())
        deadline = time.time() + timeout
        while time.time() < deadline:
            found = self._walk(root, title, 0)
            if found:
                return found
            time.sleep(0.2)
        raise AssertionError(f"no window titled {title!r} appeared")

    def _walk(self, window, title, depth):
        if depth > 4:
            return None
        name = ctypes.c_char_p()
        if self.xlib.XFetchName(self._display(), ctypes.c_ulong(window),
                                ctypes.byref(name)) and name.value:
            if name.value.decode("utf-8", "replace") == title:
                x, y = ctypes.c_int(0), ctypes.c_int(0)
                child = ctypes.c_ulong()
                self.xlib.XTranslateCoordinates(
                    self._display(), ctypes.c_ulong(window),
                    self.xlib.XDefaultRootWindow(self._display()),
                    0, 0, ctypes.byref(x), ctypes.byref(y), ctypes.byref(child))
                return (window, (x.value, y.value))
        root_return, parent_return = ctypes.c_ulong(), ctypes.c_ulong()
        children = ctypes.POINTER(ctypes.c_ulong)()
        count = ctypes.c_uint()
        if not self.xlib.XQueryTree(self._display(), ctypes.c_ulong(window),
                                    ctypes.byref(root_return), ctypes.byref(parent_return),
                                    ctypes.byref(children), ctypes.byref(count)):
            return None
        try:
            for index in range(count.value):
                found = self._walk(children[index], title, depth + 1)
                if found:
                    return found
        finally:
            if children:
                self.xlib.XFree(children)
        return None

    def move(self, x, y):
        self.xtst.XTestFakeMotionEvent(self._display(), -1, self.origin[0] + int(x),
                                       self.origin[1] + int(y), 0)
        self.xlib.XFlush(self._display())

    def click(self, x, y):
        self.move(x, y)
        time.sleep(0.15)
        self.xtst.XTestFakeButtonEvent(self._display(), 1, True, 0)
        self.xtst.XTestFakeButtonEvent(self._display(), 1, False, 0)
        self.xlib.XFlush(self._display())
        time.sleep(0.4)

    def mouse_wheel(self, x, y, notches, down=True):
        """Scroll the pane under (x, y) by `notches` wheel clicks.

        Buttons 4 and 5 are the wheel on an X11 core pointer. One notch per
        flush, with a pause between: this toolkit coalesces a burst of wheel
        events into a single scroll step, so firing twenty at once scrolls one
        line and the assertion lands on the wrong row.
        """
        self.move(x, y)
        time.sleep(0.15)
        button = 5 if down else 4
        for _ in range(notches):
            self.xtst.XTestFakeButtonEvent(self._display(), button, True, 0)
            self.xtst.XTestFakeButtonEvent(self._display(), button, False, 0)
            self.xlib.XFlush(self._display())
            time.sleep(0.12)
        time.sleep(0.4)

    def key(self, name):
        keysym = self.xlib.XStringToKeysym(name.encode())
        keycode = self.xlib.XKeysymToKeycode(self._display(), keysym)
        self.xtst.XTestFakeKeyEvent(self._display(), keycode, True, 0)
        self.xtst.XTestFakeKeyEvent(self._display(), keycode, False, 0)
        self.xlib.XFlush(self._display())

    def type(self, text):
        """Type ASCII through the keyboard, one keysym per character.

        An uppercase letter is a shifted lowercase keysym: `XStringToKeysym("R")`
        returns the keysym `R`, but no keycode maps to it unshifted, so typing it
        without Shift produces `r`. The shift is held around that one keystroke.
        The same holds for every symbol on the shifted half of a US layout: a
        colon is Shift+semicolon, so typing the `colon` keysym unshifted lands a
        semicolon and a URL silently becomes unparseable.
        """
        # XStringToKeysym resolves keysym *names*, not characters: it returns 0
        # for every punctuation mark, and a zero keysym is a zero keycode that
        # XTest silently drops. A colon vanished this way once and turned
        # `https://` into `https//`, which the app rejected without a word.
        # Every printable ASCII symbol therefore needs its name here.
        names = {" ": "space", "-": "minus", ".": "period", "/": "slash",
                 "=": "equal", ",": "comma", ";": "semicolon", "'": "apostrophe",
                 "[": "bracketleft", "]": "bracketright", "\\": "backslash",
                 "`": "grave", "\n": "Return",
                 # the shifted half of a US layout
                 "!": "exclam", "@": "at", "#": "numbersign", "$": "dollar",
                 "%": "percent", "^": "asciicircum", "&": "ampersand",
                 "*": "asterisk", "(": "parenleft", ")": "parenright",
                 "_": "underscore", "+": "plus", "{": "braceleft",
                 "}": "braceright", "|": "bar", ":": "colon",
                 "\"": "quotedbl", "<": "less", ">": "greater",
                 "?": "question", "~": "asciitilde"}
        # Characters whose keysym only exists on the shifted half of the layout.
        shifted_symbols = set("!@#$%^&*()_+{}|:\"<>?~")
        for character in text:
            shifted = character.isupper() or character in shifted_symbols
            keysym = names.get(character, character.lower() if character.isupper() else character)
            # The modifier has to be on the server's books before the key event
            # that uses it. Firing all three through one flush races: the same
            # call produced `https://` on one run and `https//` on the next, so
            # each edge is flushed and allowed to land on its own.
            if shifted:
                self._press("Shift_L", down=True)
                time.sleep(0.05)
            self.key(keysym)
            if shifted:
                time.sleep(0.05)
                self._press("Shift_L", down=False)
            # Each keystroke re-composes the field; typing faster than it can
            # re-render drops characters.
            time.sleep(0.28)
        time.sleep(0.4)

    def _press(self, name, down):
        keysym = self.xlib.XStringToKeysym(name.encode())
        keycode = self.xlib.XKeysymToKeycode(self._display(), keysym)
        self.xtst.XTestFakeKeyEvent(self._display(), keycode, bool(down), 0)
        self.xlib.XFlush(self._display())


# Sidebar rows are clicked by coordinate: the navigation pane has no per-item
# accessibility hooks on this toolkit. These offsets are measured against the
# header block above it (title, address, role line), so adding a header line
# shifts every row — check 03-overview.png before changing the layout.
def navigate(x11, display, mock, y, path, attempts=3):
    """Click a sidebar row until the page's own read is on the wire.

    The previous step may have left a dialog up for a moment while its task
    finishes, and a click that lands on that overlay is swallowed. Retrying the
    click is what makes the step about the page rather than about timing.
    """
    start = len(mock.requests)
    for _ in range(attempts):
        x11.click(57, y)
        deadline = time.time() + 5.0
        while time.time() < deadline:
            if any(r["path"] == path for r in mock.requests[start:]):
                settle(display)
                return
            time.sleep(0.1)
    raise AssertionError(f"clicking the row at y={y} never opened {path}")


def press(x11, display, mock, x, y, predicate, what, attempts=3):
    """Click a button until the request it owns is on the wire.

    A page that reloads after the previous action re-lays out its rows, so the
    pixel that held "Remove" a moment ago may hold nothing now. Retrying is what
    keeps the assertion about the button rather than about where it landed.
    """
    start = len(mock.requests)
    for _ in range(attempts):
        x11.click(x, y)
        deadline = time.time() + 5.0
        while time.time() < deadline:
            for request in list(mock.requests[start:]):
                if predicate(request):
                    settle(display)
                    return request
            time.sleep(0.1)
        settle(display)
    raise AssertionError(f"clicking ({x},{y}) never produced {what}; "
                         f"saw {[r['path'] for r in mock.requests[start:]]}")


def _target(display):
    """The window to capture: the app's, or the root before it is known."""
    window = _APP_WINDOWS.get(display)
    return hex(window) if window else "root"


def screenshot(display, path):
    """Capture the app window on the private Xwayland.

    Not `grim`: the private Xwayland renders into the operator's compositor as
    one nested window, so a session screenshot shows the app scaled and clipped
    inside it.

    Not the X root either, even though it holds the app: nothing composites this
    display, so the root keeps whatever it had when the window was mapped. Only
    the window itself is redrawn, which is why this asks X11 for its id.
    """
    subprocess.run(["magick", "import", "-display", display, "-window", _target(display), path],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


# ── the run ─────────────────────────────────────────────────────────────────

def frame_mean(display):
    """The average pixel of the app window, as a cheap frame fingerprint."""
    return f"{frame_value(display):.3f}"


def frame_value(display):
    """The same fingerprint as a number, so it can be compared with a tolerance."""
    raw = subprocess.run(["magick", "import", "-display", display, "-window", _target(display),
                          "png:-"], check=True, capture_output=True).stdout
    out = subprocess.run(["magick", "-", "-format", "%[mean]", "info:"], input=raw,
                         check=True, capture_output=True)
    return float(out.stdout.decode().strip())


def badge_color(display):
    """The sidebar gateway badge's dot colour, sampled from the real window.

    The card's whole job is to say whether the gateway is reachable and whether
    it accepts this key, so the two failure states are asserted on pixels rather
    than on a label a screenshot would only show if it were read by eye.
    """
    raw = subprocess.run(["magick", "import", "-display", display, "-window", _target(display),
                          "png:-"], check=True, capture_output=True).stdout
    out = subprocess.run(["magick", "-", "-crop", "1x1+37+93", "-format", "%[pixel:p{0,0}]",
                          "info:"], input=raw, check=True, capture_output=True)
    return out.stdout.decode().strip()


# The badge dots. Each tone has a light and a dark value, and step 14 runs after
# the theme pass above, so the assertion has to accept whichever is on screen.
BADGE_OK = {"srgb(4,120,87)", "srgb(110,231,183)"}
BADGE_WARN = {"srgb(180,83,9)", "srgb(252,211,77)"}
BADGE_ERROR = {"srgb(190,18,60)", "srgb(253,164,175)"}


def assert_no_fallback_paint(display, what):
    """Fail if GTK4's GskCairoRenderer drew its #FF69B4 fallback rectangle."""
    raw = subprocess.run(["magick", "import", "-display", display, "-window", _target(display),
                          "png:-"], check=True, capture_output=True).stdout
    out = subprocess.run(
        ["magick", "-", "-fuzz", "2%", "-fill", "black", "+opaque", "rgb(255,105,180)",
         "-format", "%[fx:mean]", "info:"],
        input=raw, check=True, capture_output=True,
    )
    ratio = float(out.stdout.decode().strip())
    assert ratio <= 0.001, (
        f"{what}: detected GTK fallback hotpink (#FF69B4) area ratio={ratio:.4f}"
    )


# A text field draws a blinking caret. That repaint is a few pixels of a
# 936x660 window, so it moves the frame mean by well under two units while a page
# change moves it by hundreds. `settle` therefore compares with a tolerance:
# without one, a focused field never looks still and every wait times out.
# Measured on a dialog with a focused field: consecutive frames differ by 1.7.
STILL = 5.0


def wait_frame_change(display, baseline, timeout=30.0):
    """Wait until the picture differs from `baseline` by more than a caret.

    `settle` only waits for a frame to become stable. On this software X11
    path a click can be followed by several stable old frames before the new
    page paints, so 'stable' alone took screenshots of the previous page.
    """
    deadline = time.time() + timeout
    while time.time() < deadline:
        if abs(frame_value(display) - baseline) > STILL:
            return
        time.sleep(0.3)
    raise AssertionError("the window never left the previous frame")


def settle(display, quiet=1.2, timeout=30.0):
    """Wait until the frame stops changing.

    The private Xwayland renders in software: a page with a few rows takes
    seconds to paint, so a fixed sleep either clicks into "Loading..." or
    doubles the run time. Waiting on the pixels is both faster and correct.
    """
    deadline = time.time() + timeout
    last = frame_value(display)
    stable_since = time.time()
    while time.time() < deadline:
        time.sleep(0.3)
        current = frame_value(display)
        if abs(current - last) > STILL:
            last = current
            stable_since = time.time()
        elif time.time() - stable_since >= quiet:
            return
    raise AssertionError("the window never stopped repainting")


def start_display():
    """A private Xwayland, so the operator's session is untouched.

    The application is then pinned to the X11 backend: a GTK4 window on the
    session's own Wayland compositor is not an X11 window, so XTest cannot type
    into it and XFetchName cannot find it. Xwayland itself still needs
    WAYLAND_DISPLAY to reach the compositor it runs under.
    """
    if not os.environ.get("WAYLAND_DISPLAY"):
        raise RuntimeError("no Wayland session to host Xwayland; set DISPLAY and skip this test")
    process = subprocess.Popen(["Xwayland", "-displayfd", "1", "-geometry", "1024x720"],
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    number = process.stdout.readline().strip()
    if not number:
        process.kill()
        raise RuntimeError("Xwayland did not report a display")
    time.sleep(0.8)
    return process, f":{number}"


def window_env(display):
    """The application's environment: X11 only, on the private display."""
    env = dict(os.environ)
    env["DISPLAY"] = display
    env["GDK_BACKEND"] = "x11"
    env["LITEROUTER_NO_UPDATE_CHECK"] = "1"
    env.pop("WAYLAND_DISPLAY", None)
    return env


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
    try:
        # 1. An unauthenticated gateway is answered with a key prompt, not a
        #    blank table, and the window asks for nothing else.
        first = mock.wait_for(lambda r: r["path"] == "/__literouter/status", what="status")
        assert first["auth"] == "", "the first read must carry no key"
        time.sleep(1.5)
        if shots:
            screenshot(display, os.path.join(shots, "01-auth-required.png"))

        # 2. Typing the key and pressing Connect re-reads with the key, and the
        #    key is never sent anywhere else.
        x11 = X11(display)
        print(f"window at {x11.origin}")
        x11.click(568, 219)          # the key field
        x11.type(mock.key)
        time.sleep(0.2)
        if shots:
            screenshot(display, os.path.join(shots, "02-key-entered.png"))
        before_connect = frame_value(display)
        x11.click(280, 255)          # Connect
        authed = mock.wait_for(lambda r: r["auth"] == f"Bearer {mock.key}",
                               what="authorized read")
        assert authed["path"] == "/__literouter/status", authed["path"]
        wait_frame_change(display, before_connect)
        settle(display)
        # The window update reaches the compositor in two paints on this X11
        # path: the first frame still showed the key prompt even though the
        # authorized read had already arrived. Scroll down, back up, and only
        # then capture each half, so neither PNG can be the pre-connect page.
        lower_base = frame_value(display)
        x11.mouse_wheel(500, 450, 34)
        wait_frame_change(display, lower_base)
        settle(display)
        assert_no_fallback_paint(display, "overview scrolled down")
        if shots:
            screenshot(display, os.path.join(shots, "03b-overview-lower.png"))
        top_base = frame_value(display)
        x11.mouse_wheel(500, 450, 46, down=False)
        wait_frame_change(display, top_base)
        settle(display)
        if shots:
            screenshot(display, os.path.join(shots, "03-overview-full.png"))

        # 3. The provider page, its edit dialog, and a save that must not carry
        #    a secret. The dialog is opened by clicking, so this also proves the
        #    page rendered the rows it parsed.
        x11.click(60, 249)           # Providers
        providers = mock.wait_for(lambda r: r["path"] == "/__literouter/config",
                                  what="provider read")
        assert providers["auth"] == f"Bearer {mock.key}", "a read after connect carries the key"
        settle(display)
        if shots:
            screenshot(display, os.path.join(shots, "04-providers.png"))

        before_edit = frame_value(display)
        x11.click(408, 490)          # Edit on the first provider
        wait_frame_change(display, before_edit)
        settle(display)
        if shots:
            screenshot(display, os.path.join(shots, "05-edit-dialog.png"))
        x11.click(400, 297)          # the name field
        time.sleep(0.4)
        x11.key("End")               # clear from the end: a click may land mid-word
        for _ in range(32):
            x11.key("BackSpace")
        time.sleep(0.4)
        x11.type("Renamed")
        time.sleep(0.5)
        if shots:
            screenshot(display, os.path.join(shots, "06-name-typed.png"))
        before_save = frame_value(display)
        x11.click(856, 645)          # Save
        saved = mock.wait_for(lambda r: r["method"] == "PUT", what="config save")
        wait_frame_change(display, before_save)
        settle(display)

        saved_index = mock.index_of(lambda r: r["method"] == "PUT")
        # The save refreshes the provider page. Navigate only after that read,
        # or the provider dialog is still closing when the next click lands.
        mock.wait_for(lambda r: r["method"] == "GET"
                      and r["path"] == "/__literouter/config",
                      after=saved_index, what="post-save provider refresh")
        settle(display)
        body = json.loads(saved["body"])
        assert "config" in body, body.keys()
        providers_out = body["config"]["providers"]
        assert len(providers_out) == 2, len(providers_out)
        renamed, untouched = providers_out
        assert renamed["id"] == "primary", "a rename must not change the id"
        assert renamed["name"] == "Renamed", renamed["name"]
        assert renamed["api_key"] == "", "a save must not invent a key"
        assert "api_key_clear" not in renamed, "a rename must not clear the stored key"
        assert untouched["api_key"] == "${BACKUP_KEY}", "an env reference stays verbatim"
        assert untouched["id"] == "backup"
        assert body["config"]["server"]["api_key"] == "", "the server key is untouched"
        assert renamed["models"] == CONFIG["config"]["providers"][0]["models"], "models survive"
        if shots:
            screenshot(display, os.path.join(shots, "07-saved.png"))

        # 4. Cancel writes nothing. The dialog is opened again and dismissed
        #    the other way, so "Cancel" is proven by the absence of a request
        #    rather than by the dialog disappearing.
        # The save in step 3 refreshes the page, and a refresh is a read. What
        # Cancel must not do is write, so the count that matters is the writes.
        writes = lambda: [r for r in mock.requests if r["method"] != "GET"]
        before = len(writes())
        before_reopen = frame_value(display)
        x11.click(408, 490)          # Edit
        wait_frame_change(display, before_reopen)
        settle(display)
        before_cancel = frame_value(display)
        x11.click(762, 645)          # Cancel
        wait_frame_change(display, before_cancel)
        settle(display)
        time.sleep(0.5)
        assert len(writes()) == before, \
            f"cancel must not write: {[r['path'] for r in writes()[before:]]}"

        # 5. The automatic mapping: preview, drop one proposal, apply. The
        #    routes that reach the gateway must name the relay's own model id,
        #    and the secrets must be exactly what the read returned.
        route_mark = len(mock.requests)
        route_before = frame_value(display)
        x11.click(60, 294)           # Routes
        mock.wait_for(lambda r: r["path"] == "/__literouter/config",
                      after=route_mark, what="route read")
        wait_frame_change(display, route_before)
        settle(display)
        before_mapping = frame_value(display)
        x11.click(755, 112)      # Auto-map models
        deadline = time.monotonic() + 20
        while abs(frame_value(display) - before_mapping) < 1000:
            if time.monotonic() >= deadline:
                raise AssertionError("Auto-map did not paint its modal")
            time.sleep(0.3)
        settle(display)
        if shots:
            screenshot(display, os.path.join(shots, "08-mapping-preview.png"))
        # Each proposal now carries an editable route name and a checkbox per
        # target, so the rows are taller and gpt-4.1's "include" box sits well
        # below the first proposal's targets.
        x11.click(52, 452)           # uncheck gpt-4.1: one spelling, one target
        time.sleep(0.4)
        x11.click(145, 550)          # Apply
        # Past the rename's save: the first PUT is step 3's, and matching it
        # again would assert against the wrong body.
        applied = mock.wait_for(lambda r: r["method"] == "PUT", what="mapping save",
                                after=saved_index + 1)

        mapped = json.loads(applied["body"])["config"]
        routes = mapped["routes"]
        assert [route["model"] for route in routes] == ["claude-sonnet-4", "gpt-4o"], routes
        by_model = {route["model"]: route for route in routes}
        assert by_model["claude-sonnet-4"]["targets"] == [
            {"provider": "primary", "model": "anthropic/claude_sonnet_4"},
            {"provider": "backup", "model": "claude-sonnet-4"},
        ], by_model["claude-sonnet-4"]["targets"]
        assert by_model["gpt-4o"]["targets"] == [
            {"provider": "primary", "model": "gpt-4o"},
            {"provider": "backup", "model": "gpt-4o"},
        ], by_model["gpt-4o"]["targets"]
        assert "gpt-4.1" not in by_model, "an unchecked proposal is not applied"
        assert mapped["providers"][0]["api_key"] == "", "applying a mapping keeps the stored key"
        assert "api_key_clear" not in mapped["providers"][0]
        assert mapped["providers"][1]["api_key"] == "${BACKUP_KEY}"
        assert mapped["providers"][0]["name"] == "Renamed", "the rename from step 3 survives"
        if shots:
            screenshot(display, os.path.join(shots, "09-mapping-applied.png"))

        # 6. Logs: the page asks for a window of entries, and typing a query
        #    filters what is on screen. A filter is a view concern, so the only
        #    request it may make is the one that opened the page.
        navigate(x11, display, mock, 336, "/__literouter/logs?since=0&limit=80")
        before_typing = frame_mean(display)
        writes_before = len(writes())
        x11.click(400, 131)          # the search field
        x11.type("gpt-4o")
        time.sleep(0.6)
        after_typing = frame_mean(display)
        assert after_typing != before_typing, "typing a query must redraw the list"
        assert len(writes()) == writes_before, \
            f"filtering must not write: {[r['path'] for r in writes()[writes_before:]]}"
        if shots:
            screenshot(display, os.path.join(shots, "10-logs-filtered.png"))

        # A chip narrows by outcome. Same rule: no request, but the picture moves.
        before_chip = frame_mean(display)
        x11.click(525, 176)          # 错误 / errors
        time.sleep(0.8)
        assert frame_mean(display) != before_chip, "an outcome chip must redraw the list"
        if shots:
            screenshot(display, os.path.join(shots, "11-logs-errors.png"))

        # 7. Plugins: the installed list and the market are two reads, and the
        #    market marks what is already installed instead of hiding it.
        navigate(x11, display, mock, 380, "/__literouter/plugins")
        mock.wait_for(lambda r: r["path"] == "/__literouter/plugins/market",
                      what="market read")
        settle(display)
        # Opening the page reads the login state and nothing else. A login that
        # started here would refresh a token the operator never asked for.
        assert not [r for r in mock.requests if r["path"].endswith("/plugins/login/start")], \
            "opening the plugin page must not start a login"
        assert not [r for r in mock.requests if r["path"].endswith("/plugins/login/complete")], \
            "opening the plugin page must not complete a login"
        if shots:
            screenshot(display, os.path.join(shots, "12-plugins.png"))

        # 8. A login is started on request and cancelled on request. Neither
        #    step may be reached by merely opening the page.
        started = press(x11, display, mock, 730, 306,
                        lambda r: r["path"].endswith("/plugins/login/start"), "login start")
        assert started["method"] == "POST", started["method"]
        # `/plugins/login/start` names the provider; only the later complete and
        # cancel calls carry the session id the start answered with.
        assert json.loads(started["body"])["provider"] == "claude-code", started["body"]
        settle(display)
        if shots:
            screenshot(display, os.path.join(shots, "13-login-dialog.png"))

        cancelled = press(x11, display, mock, 856, 476,
                          lambda r: r["path"].endswith("/plugins/login/cancel"), "login cancel")
        assert json.loads(cancelled["body"])["id"] == "s1", cancelled["body"]
        settle(display)

        # 8b. The native OAuth dialog is exercised all the way through: start,
        # read the address on screen, paste the callback, and complete. This
        # is the flow described in plugins.md — cancel alone is not enough.
        started = press(x11, display, mock, 730, 306,
                        lambda r: r["path"].endswith("/plugins/login/start"), "login start again")
        assert json.loads(started["body"])["provider"] == "claude-code", started["body"]
        settle(display)
        x11.click(470, 428)          # the callback URL field in the login dialog
        x11.type("http://127.0.0.1:1/cb?code=abc")
        time.sleep(0.5)
        if shots:
            screenshot(display, os.path.join(shots, "13b-login-callback.png"))
        completed = press(x11, display, mock, 145, 476,
                          lambda r: r["path"].endswith("/plugins/login/complete"),
                          "login complete")
        assert json.loads(completed["body"])["id"] == "s1", completed["body"]
        assert json.loads(completed["body"])["callback"] == "http://127.0.0.1:1/cb?code=abc", \
            completed["body"]
        settle(display)
        if shots:
            screenshot(display, os.path.join(shots, "13c-login-complete.png"))

        # 9. Installing from the market is one POST naming the entry.
        # The tab strip is repainted after the login dialog closes, and a click
        # that lands during that repaint is swallowed. Retry until the pixels
        # show the market list, which is what the install button needs.
        # The market list is already fetched when the page opens, so switching
        # tabs sends nothing and there is no request to wait on. Retry the tab
        # switch and the install click together instead: the install POST only
        # exists on the market tab, so it is the honest signal that both landed.
        installed = None
        for _ in range(3):
            settle(display)
            before_market = frame_value(display)
            x11.click(750, 175)      # Discover Market
            try:
                wait_frame_change(display, before_market, timeout=6.0)
            except AssertionError:
                pass
            settle(display)
            if shots:
                screenshot(display, os.path.join(shots, "13d-market.png"))
            start = len(mock.requests)
            x11.click(858, 491)      # Install on the first market row
            deadline = time.time() + 5.0
            while time.time() < deadline and installed is None:
                for request in list(mock.requests[start:]):
                    if request["path"].endswith("/plugins/market/install"):
                        installed = request
                        break
                time.sleep(0.1)
            if installed is not None:
                break
        assert installed is not None, "the market tab never reached the install button"
        settle(display)
        assert json.loads(installed["body"])["id"] == "model-map", installed["body"]
        install_index = mock.index_of(lambda r: r["path"].endswith("/plugins/market/install"))
        mock.wait_for(lambda r: r["method"] == "GET"
                      and r["path"] == "/__literouter/plugins/market",
                      after=install_index + 1, what="installed market refresh")
        settle(display)

        # 10. The enable switch writes {id, enabled} and nothing else, so it
        #     cannot overwrite options this window does not edit.
        # The market refresh above repaints the list, so `wait_frame_change`
        # accepted a frame that had changed for that reason while the tab click
        # was still swallowed — and the switch click then landed on a market row
        # that has no switch. Retry the tab switch and the switch click as a
        # pair: the toggle POST only exists on the Installed tab, so it is the
        # honest signal that both landed.
        toggled = None
        for _ in range(3):
            settle(display)
            x11.click(420, 175)      # Installed
            settle(display)
            if shots:
                screenshot(display, os.path.join(shots, "13e-installed.png"))
            start = len(mock.requests)
            x11.click(612, 306)      # the enable switch on the first row
            deadline = time.time() + 5.0
            while time.time() < deadline and toggled is None:
                for request in list(mock.requests[start:]):
                    if request["method"] == "POST" and request["path"] == "/__literouter/plugins":
                        toggled = request
                        break
                time.sleep(0.1)
            if toggled is not None:
                break
        assert toggled is not None, "the Installed tab never reached the enable switch"
        toggle_body = json.loads(toggled["body"])
        assert set(toggle_body) == {"id", "enabled"}, toggle_body
        assert toggle_body["id"] == "claude-code", toggle_body
        assert toggle_body["enabled"] is False, "a switch that was on must send off"

        # 11. Removing is its own request, and it is not a config write.
        settle(display)
        # The toggle above reloads the list, so the row can still be re-laying
        # out when this click lands. Retry until the confirm dialog paints
        # rather than assuming the first pixel still holds the button.
        # A modal dims the whole window, which moves the frame fingerprint far
        # more than the row re-layout the toggle above triggers. Waiting for
        # "any change" broke early on that re-layout, so the confirm click then
        # landed on a page with no dialog on it.
        # A modal's dimming is permanent, a row re-layout is not. The first
        # delta over the threshold can be either, so it only counts once the
        # frame has settled and the delta is *still* there; without that check
        # this loop accepted a repaint as a dialog and then clicked a confirm
        # button that was not on screen.
        opened = False
        for attempt in range(3):
            before_remove = frame_value(display)
            x11.click(860, 306)
            deadline = time.time() + 8.0
            while time.time() < deadline:
                if abs(frame_value(display) - before_remove) > 200.0:
                    break
                time.sleep(0.3)
            settle(display)
            if abs(frame_value(display) - before_remove) > 200.0:
                opened = True
                break
        assert opened, "the remove confirmation never opened"
        time.sleep(0.4)
        if shots:
            screenshot(display, os.path.join(shots, "13e-plugin-remove.png"))
        removed = press(x11, display, mock, 862, 404,
                        lambda r: r["path"].endswith("/plugins/remove"), "plugin remove")
        assert json.loads(removed["body"])["id"] == "claude-code", removed["body"]

        # 12. Settings are edited as a draft and written by one save. Typing
        #     alone must not reach the gateway, and the document that is written
        #     keeps every secret reference exactly as it was read.
        settings_mark = len(mock.requests)
        settings_before = frame_value(display)
        navigate(x11, display, mock, 424, "/__literouter/config")
        mock.wait_for(lambda r: r["path"] == "/__literouter/status",
                      after=settings_mark, what="settings status read")
        wait_frame_change(display, settings_before)
        settle(display)
        x11.mouse_wheel(750, 450, 26)
        settle(display)
        if shots:
            screenshot(display, os.path.join(shots, "14-settings.png"))

        # A switch has no partial state to type into, so it saves at once and
        # proves the write path end to end: the document that reaches the
        # gateway keeps the secrets it was read with and only the flag moved.
        switch_index = len(mock.requests)
        x11.click(502, 597)          # the "reload on config change" switch
        toggled = mock.wait_for(lambda r: r["method"] == "PUT", what="settings save",
                                after=switch_index)
        document = json.loads(toggled["body"])["config"]
        assert document["server"]["reload_on_change"] is True, \
            document["server"]["reload_on_change"]
        assert document["server"]["api_key"] == "", "the admin key is never invented"
        assert "api_key_clear" not in document["server"], "saving must not clear the key"
        assert document["providers"][1]["api_key"] == "${BACKUP_KEY}", \
            "an env reference survives a settings save"
        assert document["routes"] == mapped["routes"], "saving settings keeps the routes"
        mock.wait_for(lambda r: r["method"] == "GET"
                      and r["path"] == "/__literouter/status",
                      after=switch_index, what="settings save refresh")
        settle(display)
        x11.mouse_wheel(750, 450, 30)
        settle(display)
        if shots:
            screenshot(display, os.path.join(shots, "15-settings-saved.png"))

        # A text row accumulates a draft instead: typing marks the page as
        # unsaved, and Discard drops it without a request. The exact characters
        # that land are not the point — the badge and the absent write are.
        writes_before_draft = len(writes())
        draft_before = frame_mean(display)
        x11.click(600, 493)          # the port field
        time.sleep(0.6)
        x11.type("9")
        time.sleep(1.0)
        settle(display)
        assert frame_mean(display) != draft_before, "typing a setting must mark it unsaved"
        if shots:
            screenshot(display, os.path.join(shots, "16-settings-draft.png"))
        x11.click(795, 684)          # 放弃 / discard
        settle(display)
        time.sleep(0.4)
        assert len(writes()) == writes_before_draft, \
            f"discard must not write: {[r['path'] for r in writes()[writes_before_draft:]]}"

        # Scrolling the settings page must also render cleanly without GTK fallback.
        settings_scroll_base = frame_value(display)
        x11.mouse_wheel(750, 450, 26, down=False)
        wait_frame_change(display, settings_scroll_base)
        settle(display)
        assert_no_fallback_paint(display, "settings scrolled up")
        x11.mouse_wheel(750, 450, 26)
        settle(display)

        # 13. The window is still alive: closing it is the operator's decision,
        #    and nothing here restarts or stops a gateway.
        assert window.poll() is None, f"window exited: {window.returncode}"

        # Both runtime themes must reach every page, not just the sidebar.
        for theme in ("light", "dark"):
            if theme == "dark":
                light_mean = frame_value(display)
                x11.click(34, 706)
                deadline = time.monotonic() + 30.0
                while frame_value(display) >= light_mean * 0.7:
                    if time.monotonic() >= deadline:
                        raise AssertionError("dark theme did not repaint")
                    time.sleep(0.3)
                settle(display)
                assert frame_value(display) < light_mean * 0.7, "dark theme did not repaint"
            for name, y, endpoint in (
                ("overview", 204, "/__literouter/status"),
                ("providers", 249, "/__literouter/config"),
                ("routes", 294, "/__literouter/config"),
                ("logs", 336, "/__literouter/logs"),
                ("plugins", 380, "/__literouter/plugins"),
                ("settings", 424, "/__literouter/config"),
            ):
                mark = len(mock.requests)
                x11.click(60, y)
                mock.wait_for(lambda r: r["path"].startswith(endpoint),
                              after=mark, what=f"{theme} {name}")
                if name == "plugins":
                    mock.wait_for(lambda r: r["path"] == "/__literouter/plugins/market",
                                  after=mark, what=f"{theme} {name} market")
                elif name == "settings":
                    mock.wait_for(lambda r: r["path"] == "/__literouter/status",
                                  after=mark, what=f"{theme} {name} status")
                time.sleep(2.5)
                settle(display)
                assert_no_fallback_paint(display, f"{theme} {name}")
                if shots:
                    screenshot(display, os.path.join(shots, f"theme-{theme}-{name}.png"))
            before_dialog = frame_value(display)
            x11.click(798, 41)
            deadline = time.monotonic() + 20
            while abs(frame_value(display) - before_dialog) < 200:
                if time.monotonic() >= deadline:
                    raise AssertionError(f"{theme} config dialog did not paint")
                time.sleep(0.3)
            settle(display)
            assert_no_fallback_paint(display, f"{theme} config dialog")
            if shots:
                screenshot(display, os.path.join(shots, f"theme-{theme}-dialog.png"))
            before_close = frame_value(display)
            x11.click(789, 590)              # Explicit Cancel; Escape does not close this dialog
            wait_frame_change(display, before_close)
            settle(display)

        # 14. A gateway that stops answering is reported, not silently blank —
        # and the sidebar card says so too. A card reading "Online" beside a
        # page reading "Gateway unavailable" is the one thing that makes this
        # card worse than no card, so the badge is asserted on its own pixels.
        server.shutdown()
        time.sleep(0.5)
        before_error = frame_mean(display)
        x11.click(877, 42)           # 刷新 / refresh
        # The error state is painted after the request fails, and a software
        # Xwayland takes seconds to repaint. A fixed sleep raced it: the frame
        # had changed by 3.0s and not by 2.0s. Wait for the change, bounded.
        deadline = time.time() + 20.0
        while time.time() < deadline and frame_mean(display) == before_error:
            time.sleep(0.3)
        assert frame_mean(display) != before_error, "a dead gateway must change the page"
        # The badge repaints on the same read that produced the error page, but
        # the screenshot above can still catch the frame before it lands.
        deadline = time.time() + 20.0
        while time.time() < deadline and badge_color(display) not in BADGE_ERROR:
            time.sleep(0.4)
        assert badge_color(display) in BADGE_ERROR, (
            f"an unreachable gateway must turn the sidebar badge red, "
            f"saw {badge_color(display)}")
        assert window.poll() is None, "an unreachable gateway must not close the window"
        if shots:
            screenshot(display, os.path.join(shots, "17-gateway-down.png"))

        print(f"PASS: auth prompt, key connect, full overview, provider rename, cancel, "
              f"mapping apply, logs filter, plugin login complete and cancel, market install, "
              f"plugin toggle and remove, settings draft save, dead-gateway error "
              f"({len(mock.requests)} requests)")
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
