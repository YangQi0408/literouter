#!/usr/bin/env python3
"""Linux tray integration checks on a private bus and dynamic ports.

Run with /usr/bin/python3 scripts/verify_tray.py --tray PATH --cli PATH.
Requires python3-dbus and PyGObject. Never uses the user's bus, browser or config.
"""
import argparse
import http.client
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import threading
import time

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import Gio, GLib
try:
    from gi.repository import GioUnix
    DesktopAppInfo = GioUnix.DesktopAppInfo
except ImportError:
    DesktopAppInfo = Gio.DesktopAppInfo


def call(port, path, method="GET"):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    try:
        connection.request(method, path)
        response = connection.getresponse()
        body = response.read()
        assert response.status == 200, (response.status, body)
        return body
    finally:
        connection.close()


def until(predicate, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.03)
    raise AssertionError("timed out waiting for fixture")


def listener(state, process=None):
    def ready():
        if process is not None:
            assert process.poll() is None, f"fixture exited: {process.returncode}"
        for record in state.glob("literouter-*.pid"):
            try:
                value = json.loads(record.read_text())
                assert value["port"] != 8787
                call(value["port"], "/health")
                return value
            except (OSError, json.JSONDecodeError):
                pass
        return None
    return until(ready)


def stopped(port):
    try:
        call(port, "/health")
        return False
    except OSError:
        return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tray", required=True, type=Path)
    parser.add_argument("--cli", required=True, type=Path)
    args = parser.parse_args()
    tray, cli = args.tray.resolve(), args.cli.resolve()
    # Use the disk rather than /tmp's user-quota-limited tmpfs.
    with tempfile.TemporaryDirectory(prefix="lr-tray-check-", dir=Path.home()) as temporary:
        root = Path(temporary)
        config = root / 'cfg with $%"\\/config.json'
        config.parent.mkdir()
        state = root / 'state with $%"\\'
        state.mkdir()
        config.write_text(json.dumps({"schema": 3, "server": {
            "host": "127.0.0.1", "port": 0, "persist_telemetry": False},
            "providers": [], "routes": []}))
        stub_dir = root / "bin"
        stub_dir.mkdir()
        stub = stub_dir / "xdg-open"
        stub.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "$LR_OPENED"\n')
        stub.chmod(0o755)
        daemon = subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--print-address=1"],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        address = daemon.stdout.readline().strip()
        assert address.startswith("unix:"), address
        env = os.environ.copy() | {"DBUS_SESSION_BUS_ADDRESS": address,
            "LITEROUTER_CONFIG": str(config), "LITEROUTER_STATE_DIR": str(state),
            "HOME": str(root / "home"), "XDG_CONFIG_HOME": str(root / "xdg"),
            "PATH": str(stub_dir) + ":" + os.environ["PATH"],
            "LR_OPENED": str(root / "opened.txt"), "LITEROUTER_LANG": "en"}
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        bus = dbus.bus.BusConnection(address)
        registered = []

        class Watcher(dbus.service.Object):
            @dbus.service.method("org.freedesktop.DBus.Peer", in_signature="", out_signature="")
            def Ping(self):
                pass

            @dbus.service.method("org.kde.StatusNotifierWatcher", in_signature="s", out_signature="",
                                 sender_keyword="sender")
            def RegisterStatusNotifierItem(self, service, sender=None):
                registered.append(str(sender if str(service).startswith("/") else service))

        loop = GLib.MainLoop()
        dispatcher = threading.Thread(target=loop.run, daemon=True)
        dispatcher.start()
        children = []
        owner = None
        watcher = None
        context = None
        owned_port = None
        with (root / "tray.log").open("wb") as log:
            def spawn(program, *arguments, environment=env):
                process = subprocess.Popen([str(program), *arguments], env=environment,
                                           stdout=log, stderr=log)
                children.append(process)
                return process

            def menu(service, entry):
                interface = dbus.Interface(bus.get_object(service, "/org/freedesktop/DBusMenu"),
                                           "com.canonical.dbusmenu")
                interface.Event(dbus.Int32(entry), "clicked", dbus.Int32(0, variant_level=1),
                                dbus.UInt32(0), timeout=3)

            def opens():
                path = root / "opened.txt"
                return path.read_text().splitlines() if path.exists() else []

            try:
                # Quiet autostart must survive a panel that registers later.
                app = spawn(tray, "--quiet")
                time.sleep(0.7)
                assert app.poll() is None and not list(state.glob("literouter-*.pid"))
                owner = dbus.service.BusName("org.kde.StatusNotifierWatcher", bus=bus)
                watcher = Watcher(bus, "/StatusNotifierWatcher")
                record = listener(state, app)
                port = record["port"]
                until(lambda: registered)
                assert not opens(), "quiet launch opened the browser"
                service = registered[-1]
                start = time.monotonic()
                menu(service, 1)
                until(lambda: len(opens()) == 1)
                assert time.monotonic() - start < 1, "Show waited for the health timer"
                assert opens() == [f"http://127.0.0.1:{port}/ui/"]
                call(port, "/health")
                # Measure main-thread wakeups, rather than total gateway workers.
                def wakeups():
                    status = Path(f"/proc/{app.pid}/task/{app.pid}/status").read_text()
                    return int(next(line.split(":")[1] for line in status.splitlines()
                                    if line.startswith("voluntary_ctxt_switches:")))
                before = wakeups()
                time.sleep(3)
                delta = wakeups() - before
                assert delta < 15, f"tray still polls frequently: {delta} wakes in 3s"
                rss = next(line.strip() for line in Path(f"/proc/{app.pid}/status").read_text()
                           .splitlines() if line.startswith("VmRSS:"))
                print(f"PASS quiet launch, delayed panel, immediate Show; {delta} wakes/3s; {rss}")
                menu(service, 3)
                assert app.wait(timeout=5) == 0
                assert stopped(port)
                print("PASS menu Exit stops the owned gateway")

                # The generated desktop entry must actually launch with escaped
                # paths and without the terminal's LITEROUTER_* environment.
                link = root / 'app with $%"\\'
                link.symlink_to(tray.parent, target_is_directory=True)
                app = spawn(link / tray.name, "--quiet", "--autostart")
                port = listener(state, app)["port"]
                entry = root / "xdg/autostart/literouter.desktop"
                assert "--quiet" in entry.read_text()
                context = Gio.AppLaunchContext()
                for key, value in env.items():
                    context.setenv(key, value)
                context.unsetenv("LITEROUTER_CONFIG")
                context.unsetenv("LITEROUTER_STATE_DIR")
                try:
                    desktop = DesktopAppInfo.new_from_filename(str(entry))
                except TypeError as error:
                    raise AssertionError(entry.read_text()) from error
                assert desktop is not None
                call(port, "/__literouter/shutdown", "POST")
                assert app.wait(timeout=5) == 0
                assert desktop.launch([], context)
                record = listener(state)
                owned_port = record["port"]
                time.sleep(0.3)
                assert len(opens()) == 1, "login launch opened the browser"
                call(owned_port, "/__literouter/shutdown", "POST")
                until(lambda: stopped(owned_port))
                owned_port = None
                print("PASS real desktop entry launch retains escaped config/state/launcher paths")

                # Manual launch opens once; SIGTERM can interrupt a blocking poll.
                previous = len(opens())
                app = spawn(tray)
                port = listener(state, app)["port"]
                until(lambda: len(opens()) == previous + 1)
                app.send_signal(signal.SIGTERM)
                assert app.wait(timeout=5) == 0 and stopped(port)
                print("PASS manual browser launch and signal shutdown")

                # Exit may stop only a gateway this process started.
                gateway = spawn(cli, "serve", "--quiet")
                port = listener(state, gateway)["port"]
                previous = len(registered)
                app = spawn(tray, "--quiet")
                until(lambda: len(registered) > previous)
                menu(registered[-1], 3)
                assert app.wait(timeout=5) == 0 and gateway.poll() is None
                call(port, "/health")
                call(port, "/__literouter/shutdown", "POST")
                assert gateway.wait(timeout=5) == 0
                print("PASS attached tray Exit leaves the external CLI running")
            finally:
                if owned_port is not None:
                    try:
                        call(owned_port, "/__literouter/shutdown", "POST")
                    except OSError:
                        pass
                for process in children:
                    if process.poll() is None:
                        process.terminate()
                        try:
                            process.wait(timeout=5)
                        except subprocess.TimeoutExpired:
                            process.kill()
                            process.wait(timeout=5)
                loop.quit()
                dispatcher.join(timeout=2)
                if watcher is not None:
                    watcher.remove_from_connection()
                if owner is not None:
                    bus.release_name("org.kde.StatusNotifierWatcher")
                    owner = None
                bus.close()
                daemon.terminate()
                daemon.wait(timeout=5)


if __name__ == "__main__":
    main()
