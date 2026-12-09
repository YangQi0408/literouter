"""Exercise configuration drafts and log polling on a private display and mock API."""
import argparse
import json
import os
import subprocess
import threading
import time
import tempfile
import signal
import sys
from pathlib import Path
from http.server import BaseHTTPRequestHandler, HTTPServer

import ui_crud as C
import ui_e2e as E
import tray_lifecycle as T


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--shots", required=True)
    parser.add_argument("--inspect", action="store_true")
    args = parser.parse_args()
    os.makedirs(args.shots, exist_ok=True)
    mock = C.Mock()
    C.LOGS = E.LOGS
    work = Path(tempfile.mkdtemp(prefix="lr-file-portal-"))
    imported = {"server": {"api_key": "${ADMIN}"}, "providers": [], "routes": []}
    (work / "import.json").write_text(json.dumps(imported))
    plugin_dir = work / "plugin-src"
    plugin_dir.mkdir()
    (plugin_dir / "literouter.json").write_text(
        '{"id":"local-test","name":"Local test","main":"index.mjs"}')
    (plugin_dir / "index.mjs").write_text("export const ping = 1;\n")
    (plugin_dir / "ignored.txt").write_text("not a plugin file\n")
    bus, bus_pid = T.private_bus()
    portal = subprocess.Popen([sys.executable, str(Path(__file__).with_name("fake_file_portal.py")), str(work)],
                              env=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=bus), stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
    assert portal.stdout.readline().strip() == "ready"
    server = HTTPServer(("127.0.0.1", 0), type("Handler", (BaseHTTPRequestHandler,), {
        "do_GET": lambda self: mock.handle(self),
        "do_PUT": lambda self: mock.handle(self),
        "do_POST": lambda self: mock.handle(self),
        "log_message": lambda self, *args: None,
    }))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    display_process, display = E.start_display()
    window = subprocess.Popen([os.path.abspath(args.binary), "--port", str(server.server_port)],
                              env=dict(E.window_env(display), DBUS_SESSION_BUS_ADDRESS=bus), stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, text=True)
    failed = False
    try:
        mock.wait_for(lambda r: r["path"].endswith("/status"))
        E.settle(display)
        x = E.X11(display)
        x.click(568, 219)
        x.type(mock.key)
        b_login = E.frame_value(display)
        x.click(280, 255)
        mock.wait_for(lambda r: r["auth"] == f"Bearer {mock.key}")
        E.wait_frame_change(display, b_login)
        E.settle(display)
        mark = len(mock.requests)
        E.navigate(x, display, mock, 424, "/__literouter/config")
        # The settings page also fetches /status for the cache card. Waiting for
        # that second read keeps the JSON button out of its disabled state when
        # the test clicks it.
        mock.wait_for(lambda r: r["path"] == "/__literouter/status", after=mark,
                      what="settings status read")
        time.sleep(2.0)
        E.settle(display)
        dialog_before = E.frame_value(display)
        x.click(798, 41)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline and abs(E.frame_value(display) - dialog_before) < 200:
            time.sleep(0.3)
        assert abs(E.frame_value(display) - dialog_before) >= 200, "config dialog never opened"
        E.settle(display)
        E.screenshot(display, os.path.join(args.shots, "01-config-dialog.png"))
        if args.inspect:
            return
        x.click(85, 590)   # Import through the private portal, not a gateway write.
        time.sleep(3.5)
        E.settle(display)
        E.screenshot(display, os.path.join(args.shots, "01b-imported.png"))
        assert not mock.writes(), "importing a file must only replace the draft"
        x.click(166, 524)  # Shorter imported draft moves the dialog footer up.
        deadline = time.monotonic() + 10
        exported = work / "literouter-config.json"
        while not exported.exists() and time.monotonic() < deadline:
            time.sleep(0.1)
        assert exported.exists(), "export must answer through the private file portal"
        assert json.loads(exported.read_text()) == imported
        x.click(300, 250)  # Refocus the document before selecting all.
        # Field focus starts in the JSON editor. Replace the whole draft.
        x._press("Control_L", True)
        x.key("a")
        x._press("Control_L", False)
        x.type('{"server":{},"providers":[],"routes":[]}')
        E.settle(display)
        E.screenshot(display, os.path.join(args.shots, "02-config-draft.png"))
        assert not mock.writes(), "editing a draft must not write"
        # 10-line min MultiLine keeps footer height stable across short drafts.
        x.click(236, 524)  # Copy
        x._press("Control_L", True)
        x.key("a")
        x._press("Control_L", False)
        x.key("BackSpace")
        x._press("Control_L", True)
        x.key("v")
        x._press("Control_L", False)
        E.settle(display)
        E.screenshot(display, os.path.join(args.shots, "03-pasted.png"))
        mark = len(mock.requests)
        x.click(859, 524)
        written = mock.wait_for(lambda r: r["method"] == "PUT", after=mark)
        assert mock.config_document(written) == {"server": {}, "providers": [], "routes": []}
        print("PASS: JSON draft makes no write; copy/paste and explicit save preserve the document")
        print("PASS: native file import/export preserve environment references; import sends no PUT")
        E.navigate(x, display, mock, 336, "/__literouter/logs?since=0&limit=80")
        E.screenshot(display, os.path.join(args.shots, "04-logs.png"))
        mark = len(mock.requests)
        mock.wait_for(lambda r: "/logs?" in r["path"], after=mark, what="automatic log refresh")
        x.click(572, 258)  # Pause
        E.settle(display)
        E.screenshot(display, os.path.join(args.shots, "04a-paused.png"))
        time.sleep(1)
        mark = len(mock.requests)
        time.sleep(4)
        assert not any("/logs?" in r["path"] for r in mock.requests[mark:]), "pause must stop polling"
        x.click(312, 258)  # CSV export
        E.settle(display)
        E.screenshot(display, os.path.join(args.shots, "04b-csv.png"))
        deadline = time.monotonic() + 10
        while not (work / "literouter-logs.csv").exists() and time.monotonic() < deadline:
            time.sleep(0.1)
        x.click(400, 258)  # JSON export
        deadline = time.monotonic() + 10
        while not (work / "literouter-logs.json").exists() and time.monotonic() < deadline:
            time.sleep(0.1)
        assert (work / "literouter-logs.csv").exists(), "CSV export must answer through the private file portal"
        assert (work / "literouter-logs.json").exists(), "JSON export must answer through the private file portal"
        assert len(json.loads((work / "literouter-logs.json").read_text())) == len(C.LOGS["entries"])
        x.click(490, 258)  # Clear view also keeps polling paused.
        E.settle(display)
        E.screenshot(display, os.path.join(args.shots, "05-logs-cleared.png"))
        mark = len(mock.requests)
        x.click(572, 258)  # Resume
        mock.wait_for(lambda r: "/logs?" in r["path"], after=mark, what="resumed log refresh")
        print("PASS: log auto-refresh, pause, CSV/JSON files, clear view and resume")

        mark = len(mock.requests)
        plugin_before = E.frame_value(display)
        plugin_mark = len(mock.requests)
        for attempt in range(3):
            x.click(60, 380)
            time.sleep(0.8)
            with mock.lock:
                recent = [(r["method"], r["path"]) for r in mock.requests[plugin_mark:]]
            try:
                mock.wait_for(lambda r: r["path"] == "/__literouter/plugins",
                              timeout=3, what="plugin read", after=plugin_mark)
            except AssertionError:
                if attempt == 2:
                    raise AssertionError(f"plugin navigation missed the read; saw {recent}")
                continue
            break
        E.screenshot(display, os.path.join(args.shots, "05a-plugin-nav.png"))
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            if abs(E.frame_value(display) - plugin_before) > 500:
                break
            time.sleep(0.3)
        E.settle(display, quiet=0.6)
        time.sleep(0.5)
        E.settle(display, quiet=0.6)
        mark = len(mock.requests)
        x.click(771, 112)  # Install plugin
        time.sleep(2)
        E.settle(display, quiet=0.6)
        E.screenshot(display, os.path.join(args.shots, "06-install-dialog.png"))
        if os.environ.get("LR_INSTALL_INSPECT"):
            return
        x.click(855, 344)  # Choose folder... in the install dialog
        time.sleep(2)
        E.settle(display)
        E.screenshot(display, os.path.join(args.shots, "07-install-chosen.png"))
        chosen = [json.loads(line) for line in (work / "portal.jsonl").read_text().splitlines()]
        assert chosen[-1]["method"] == "OpenFile", chosen
        assert chosen[-1]["file"] == str(plugin_dir), chosen
        mark = len(mock.requests)
        x.click(852, 470)  # Install
        installed = mock.wait_for(
            lambda r: r["path"] == "/__literouter/plugins/install",
            what="local plugin install", after=mark)
        body = json.loads(installed["body"])
        assert "folder" not in body, body
        assert body["files"] == {
            "literouter.json": (plugin_dir / "literouter.json").read_text(),
            "index.mjs": (plugin_dir / "index.mjs").read_text(),
        }, body["files"]
        E.settle(display)
        E.screenshot(display, os.path.join(args.shots, "08-installed.png"))
        print("PASS: local plugin install uploads selected directory files, not its path")
    except Exception:
        failed = True
        raise
    finally:
        window.terminate()
        _, win_err = window.communicate(timeout=10)
        display_process.terminate()
        display_process.wait(timeout=10)
        server.shutdown()
        portal.terminate()
        _, portal_err = portal.communicate(timeout=10)
        os.kill(bus_pid, signal.SIGTERM)
        if failed:
            if portal_err:
                print("--- portal stderr ---\n" + portal_err, file=sys.stderr)
            if win_err:
                print("--- window stderr ---\n" + win_err, file=sys.stderr)


if __name__ == "__main__":
    main()
