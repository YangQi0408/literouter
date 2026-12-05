#!/usr/bin/env python3
"""The desktop shell's lifetime: tray icon, window, and who stops the gateway.

What this proves, and why each part needs a real process rather than a unit
test:

  1. `--serve --port 0` binds a kernel-assigned port and records it, so the
     window's address is the one that exists rather than the zero it asked for.
  2. A tray icon appears on the session bus, and `--quiet` starts in the tray
     with no window shown — what a login entry has to do.
  3. Activating the tray item shows the window again.
  4. Closing the window hides it and the gateway keeps answering. A close
     button that stopped the listener would be a network outage for every
     client already pointed at it.
  5. Quitting from the tray stops the gateway and removes its pid file, which
     is the old tray's semantics preserved.
  6. With no StatusNotifierWatcher, closing the window exits the process
     instead of leaving a windowless, iconless process behind.

Run:  DISPLAY=:0 python3 desktop/tests/tray_lifecycle.py <binary>
Exit status is 0 only when every check passes.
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
import tempfile
import time

# ── X11: find a window and ask whether it is on screen ───────────────────────


class _ClientMessage(ctypes.Structure):
    _fields_ = [
        ("type", ctypes.c_int), ("serial", ctypes.c_ulong),
        ("send_event", ctypes.c_int), ("display", ctypes.c_void_p),
        ("window", ctypes.c_ulong), ("message_type", ctypes.c_ulong),
        ("format", ctypes.c_int), ("data", ctypes.c_long * 5),
    ]


class _Event(ctypes.Union):
    _fields_ = [("xclient", _ClientMessage), ("pad", ctypes.c_long * 24)]


class X:
    """Just enough Xlib to map-state a window and send it a close request."""

    class Attrs(ctypes.Structure):
        _fields_ = [
            ("x", ctypes.c_int), ("y", ctypes.c_int),
            ("width", ctypes.c_int), ("height", ctypes.c_int),
            ("border_width", ctypes.c_int), ("depth", ctypes.c_int),
            ("visual", ctypes.c_void_p), ("root", ctypes.c_ulong),
            ("class_", ctypes.c_int), ("bit_gravity", ctypes.c_int),
            ("win_gravity", ctypes.c_int), ("backing_store", ctypes.c_int),
            ("backing_planes", ctypes.c_ulong), ("backing_pixel", ctypes.c_ulong),
            ("save_under", ctypes.c_int), ("colormap", ctypes.c_ulong),
            ("map_installed", ctypes.c_int), ("map_state", ctypes.c_int),
            ("all_event_masks", ctypes.c_long), ("your_event_mask", ctypes.c_long),
            ("do_not_propagate_mask", ctypes.c_long), ("override_redirect", ctypes.c_int),
            ("screen", ctypes.c_void_p),
        ]

    def __init__(self, display):
        self.xlib = ctypes.CDLL("libX11.so.6")
        self.xlib.XOpenDisplay.restype = ctypes.c_void_p
        self.xlib.XInternAtom.restype = ctypes.c_ulong
        self.xlib.XDefaultRootWindow.restype = ctypes.c_ulong
        handle = self.xlib.XOpenDisplay(display.encode())
        if not handle:
            raise RuntimeError(f"cannot open display {display}")
        self.dpy = ctypes.c_void_p(handle)
        self.display = display

    def _windows(self):
        found = []

        def walk(window):
            name = ctypes.c_char_p()
            if self.xlib.XFetchName(self.dpy, ctypes.c_ulong(window), ctypes.byref(name)) and name.value:
                found.append((window, name.value.decode("utf-8", "replace")))
            root, parent = ctypes.c_ulong(), ctypes.c_ulong()
            children = ctypes.POINTER(ctypes.c_ulong)()
            count = ctypes.c_uint()
            if self.xlib.XQueryTree(self.dpy, ctypes.c_ulong(window), ctypes.byref(root),
                                    ctypes.byref(parent), ctypes.byref(children), ctypes.byref(count)):
                for i in range(count.value):
                    walk(children[i])

        walk(self.xlib.XDefaultRootWindow(self.dpy))
        return found

    def wait_for(self, title, timeout=20.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            for window, name in self._windows():
                if name == title:
                    return window
            time.sleep(0.2)
        raise AssertionError(f"no window titled {title!r} appeared")

    def map_state(self, window):
        """2 is IsViewable, 0 is IsUnmapped (hidden)."""
        attrs = self.Attrs()
        self.xlib.XGetWindowAttributes(self.dpy, ctypes.c_ulong(window), ctypes.byref(attrs))
        return attrs.map_state

    def request_close(self, window):
        """The same WM_DELETE_WINDOW a window manager's close button sends."""
        protocols = self.xlib.XInternAtom(self.dpy, b"WM_PROTOCOLS", False)
        delete = self.xlib.XInternAtom(self.dpy, b"WM_DELETE_WINDOW", False)
        event = _Event()
        event.xclient.type = 33  # ClientMessage
        event.xclient.window = window
        event.xclient.message_type = protocols
        event.xclient.format = 32
        event.xclient.data[0] = delete
        self.xlib.XSendEvent(self.dpy, ctypes.c_ulong(window), 0, 0, ctypes.byref(event))
        self.xlib.XFlush(self.dpy)


# ── the two environments: one with a tray host, one without ──────────────────


def start_display():
    """A private Xwayland, so the operator's session is untouched."""
    if not os.environ.get("WAYLAND_DISPLAY"):
        raise RuntimeError("no Wayland session to host Xwayland")
    process = subprocess.Popen(["Xwayland", "-displayfd", "1", "-geometry", "1024x720"],
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    number = process.stdout.readline().strip()
    if not number:
        process.kill()
        raise RuntimeError("Xwayland did not report a display")
    time.sleep(0.8)
    return process, f":{number}"


def private_bus():
    """A session bus of our own. Returns (address, pid) or (None, None)."""
    out = subprocess.run(["dbus-daemon", "--session", "--print-address", "--fork",
                          "--print-pid"], capture_output=True, text=True)
    if out.returncode != 0:
        return None, None
    lines = [line.strip() for line in out.stdout.splitlines() if line.strip()]
    return lines[0], int(lines[1])


def start_watcher(bus):
    """A StatusNotifierWatcher on `bus`, so the "tray exists" case is testable.

    The operator's panel is deliberately not used: registering test icons into
    the live session would leave debris in their tray.
    """
    here = os.path.dirname(os.path.abspath(__file__))
    process = subprocess.Popen(
        [sys.executable, os.path.join(here, "fake_status_notifier_watcher.py")],
        env=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=bus),
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    deadline = time.time() + 15
    while time.time() < deadline:
        line = process.stdout.readline()
        if not line:
            if process.poll() is not None:
                raise RuntimeError(f"watcher exited: {process.stderr.read()}")
            continue
        if line.strip() == "ready":
            return process
    process.kill()
    raise RuntimeError("watcher never became ready")


def tray_items(bus):
    """Whatever the StatusNotifierWatcher on `bus` has registered, or []."""
    env = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=bus)
    out = subprocess.run(
        ["gdbus", "call", "--session", "--dest", "org.kde.StatusNotifierWatcher",
         "--object-path", "/StatusNotifierWatcher", "--method", "org.freedesktop.DBus.Properties.Get",
         "org.kde.StatusNotifierWatcher", "RegisteredStatusNotifierItems"],
        capture_output=True, text=True, env=env)
    if out.returncode != 0:
        return []
    return re.findall(r"'([^']+)'", out.stdout)


def split_item(item):
    """`RegisteredStatusNotifierItems` holds "bus name" or "bus name/object path".

    The application registers a path, so what the watcher records is
    `:1.2/StatusNotifierItem` — bus name and path joined. Every later call has
    to take it apart again; passing the joined string as a destination is what
    made the first version of this test fail with "not a valid bus name".
    """
    if item.startswith(":"):
        name, _, rest = item.partition("/")
        return name, "/" + rest
    return item, "/StatusNotifierItem"


def tray_call(bus, item, path, interface, method, *args):
    env = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=bus)
    dest, _ = split_item(item)
    out = subprocess.run(
        ["gdbus", "call", "--session", "--dest", dest, "--object-path", path,
         "--method", f"{interface}.{method}", "--", *args],
        capture_output=True, text=True, env=env)
    return out.returncode == 0, (out.stdout or out.stderr).strip()


def tray_menu(bus, item):
    """(label, id) for each actionable row, so Quit is found by name."""
    _, path = split_item(item)
    ok, text = tray_call(bus, item, f"{path}/Menu", "com.canonical.dbusmenu",
                         "GetLayout", "0", "-1", "[]")
    if not ok:
        return []
    rows = []
    for match in re.finditer(r"<\((\d+), \{([^}]*)\}", text):
        identifier = int(match.group(1))
        label = re.search(r"'label': <'([^']*)'", match.group(2))
        if label:
            rows.append((label.group(1), identifier))
    return rows


def wait_http(port, timeout=20.0):
    """The gateway's own management endpoint, unauthenticated: 401 means alive."""
    import urllib.error
    import urllib.request
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            urllib.request.urlopen(f"http://127.0.0.1:{port}/__literouter/status", timeout=1)
            return 200
        except urllib.error.HTTPError as error:
            return error.code
        except OSError:
            time.sleep(0.2)
    return 0


def pid_port(state_dir):
    """The port from the instance's own pid record, not from the config."""
    for name in os.listdir(state_dir) if os.path.isdir(state_dir) else []:
        if name.startswith("literouter-") and name.endswith(".pid"):
            with open(os.path.join(state_dir, name)) as handle:
                return json.load(handle).get("port")
    return None


# ── checks ───────────────────────────────────────────────────────────────────

checks = 0
failures = 0


def check(ok, what):
    global checks, failures
    checks += 1
    if ok:
        print(f"  ok   {what}")
    else:
        failures += 1
        print(f"  FAIL {what}")


def check_equal(actual, expected, what):
    check(actual == expected, f"{what} (expected {expected!r}, got {actual!r})")


def run_serving(binary, work, display, bus, quiet):
    env = dict(os.environ, DISPLAY=display, GDK_BACKEND="x11",
               LITEROUTER_CONFIG=os.path.join(work, "config.json"),
               LITEROUTER_STATE_DIR=os.path.join(work, "state"))
    env.pop("WAYLAND_DISPLAY", None)
    if bus:
        env["DBUS_SESSION_BUS_ADDRESS"] = bus
    else:
        env.pop("DBUS_SESSION_BUS_ADDRESS", None)
    args = [binary, "--serve", "--port", "0"] + (["--quiet"] if quiet else [])
    return subprocess.Popen(args, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def stop(process):
    if process.poll() is None:
        process.send_signal(signal.SIGTERM)
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    args = parser.parse_args()
    binary = os.path.abspath(args.binary)

    work = tempfile.mkdtemp(prefix="lr-tray-")
    os.makedirs(os.path.join(work, "state"), exist_ok=True)
    # No providers and no routes: this test is about the shell, and an empty
    # config cannot reach a network.
    with open(os.path.join(work, "config.json"), "w") as handle:
        json.dump({"schema": 3,
                   "server": {"host": "127.0.0.1", "port": 0, "api_key": "tray-test"},
                   "providers": [], "routes": []}, handle)

    display_process, display = start_display()
    x = X(display)
    process = None
    bus, bus_pid = private_bus()
    watcher = start_watcher(bus) if bus else None
    try:
        print(f"display {display}, bus {bus or 'the session one'}")

        # 1-5: a session with a tray host.
        process = run_serving(binary, work, display, bus, quiet=True)
        window = x.wait_for("literouter")
        port = pid_port(os.path.join(work, "state"))
        check(port is not None and port > 0, "--serve --port 0 records the kernel's port")
        check_equal(wait_http(port), 401, "the gateway answers on the bound port")

        items = tray_items(bus)
        check(bool(items), "a tray item is registered with the StatusNotifierWatcher")
        if items:
            item = items[-1]
            # --quiet is what a login entry passes: present, but in the tray.
            check_equal(x.map_state(window), 0, "--quiet starts hidden when a tray exists")

            _, item_path = split_item(item)
            ok, _ = tray_call(bus, item, item_path, "org.kde.StatusNotifierItem",
                              "Activate", "0", "0")
            check(ok, "the tray item answers Activate")
            time.sleep(1.5)
            check_equal(x.map_state(window), 2, "activating the tray shows the window")

            x.request_close(window)
            time.sleep(2.0)
            check_equal(x.map_state(window), 0, "closing the window hides it")
            check(process.poll() is None, "the process is still running after the close")
            check_equal(wait_http(port, timeout=5), 401, "the gateway keeps serving after the close")

            rows = tray_menu(bus, item)
            check(bool(rows), f"the tray menu has rows: {[label for label, _ in rows]}")
            quit_id = next((identifier for label, identifier in rows
                            if label in ("Quit", "退出")), None)
            check(quit_id is not None, "the tray menu offers Quit")
            if quit_id is not None:
                tray_call(bus, item, f"{item_path}/Menu", "com.canonical.dbusmenu",
                          "Event", str(quit_id), "clicked", "<0>", "0")
                try:
                    process.wait(timeout=15)
                    exited = True
                except subprocess.TimeoutExpired:
                    exited = False
                check(exited, "Quit from the tray exits the process")
                check_equal(wait_http(port, timeout=4), 0, "the port is closed after Quit")
                leftover = [name for name in os.listdir(os.path.join(work, "state"))
                            if name.endswith(".pid")]
                check(not leftover, "the pid record is removed on exit")
        stop(process)
        process = None

        # 6: no tray host at all. A private bus with no watcher is exactly the
        # GNOME-without-an-extension case.
        bare, bare_pid = private_bus()
        bare_work = tempfile.mkdtemp(prefix="lr-notray-")
        os.makedirs(os.path.join(bare_work, "state"), exist_ok=True)
        shutil.copy(os.path.join(work, "config.json"), os.path.join(bare_work, "config.json"))
        process = run_serving(binary, bare_work, display, bare, quiet=False)
        window = x.wait_for("literouter")
        port = pid_port(os.path.join(bare_work, "state"))
        check(port is not None and port > 0, "the gateway starts without a tray host")
        check_equal(x.map_state(window), 2, "without a tray the window is shown, not hidden")
        x.request_close(window)
        try:
            process.wait(timeout=15)
            exited = True
        except subprocess.TimeoutExpired:
            exited = False
        check(exited, "without a tray, closing the window exits instead of orphaning")
        check_equal(wait_http(port, timeout=4), 0, "the port is closed after that exit")
        if bare_pid:
            os.kill(bare_pid, signal.SIGTERM)
        shutil.rmtree(bare_work, ignore_errors=True)
    finally:
        if process is not None:
            stop(process)
        if watcher is not None:
            watcher.kill()
            watcher.wait(timeout=10)
        if bus_pid:
            try:
                os.kill(bus_pid, signal.SIGTERM)
            except OSError:
                pass
        display_process.terminate()
        shutil.rmtree(work, ignore_errors=True)

    print(f"\ntray lifecycle: {checks} checks, {failures} failed")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
