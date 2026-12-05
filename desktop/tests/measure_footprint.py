#!/usr/bin/env python3
"""Measure what the desktop app costs: install size and resident memory.

The point of replacing a browser console with a native window is not "it looks
different" but "it costs less to keep running". That claim needs numbers, and
numbers need a script that someone else can run — so this file is the record,
not a paragraph quoting one afternoon's `/proc` reads.

Two things are measured, both on the same temporary configuration:

  * **install size** — bytes under a staged directory. A tree that ships a
    private loader plus its shared closure is not comparable to a binary by
    itself, so the whole directory is counted.
  * **resident memory** — PSS from `/proc/<pid>/smaps_rollup`, not RSS. PSS
    splits every shared page across the processes mapping it, which is the only
    way a window toolkit's copy of fontconfig or glib does not get charged in
    full to this one process. A browser measurement is reported separately
    because it counts a browser engine the app never needed.

The process tree is walked, so a measurement that spawns helpers is not
undercounted.

    # the app: hidden with a tray, then with its window open
    python3 desktop/tests/measure_footprint.py app --binary path/to/literouter-desktop

    # a staged install directory
    python3 desktop/tests/measure_footprint.py size --path path/to/staged

    # an already-running process, e.g. the old tray build still serving
    python3 desktop/tests/measure_footprint.py pid --pid 1234

It prints one `name value` pair per line so a shell can diff two runs.
"""

import argparse
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import tray_lifecycle as T  # noqa: E402


def children(pid):
    try:
        out = subprocess.run(["pgrep", "-P", str(pid)], capture_output=True, text=True).stdout
        return [int(value) for value in out.split()]
    except (OSError, ValueError):
        return []


def tree_pss(pid):
    """PSS over the process and every descendant, counting each pid once."""
    total, seen, stack = 0, set(), [pid]
    while stack:
        current = stack.pop()
        if current in seen:
            continue
        seen.add(current)
        try:
            with open(f"/proc/{current}/smaps_rollup") as handle:
                for line in handle:
                    if line.startswith("Pss:"):
                        total += int(line.split()[1])
        except OSError:
            continue
        stack.extend(children(current))
    return total


def tree_rss(pid):
    """RSS for contrast: it charges a shared page to every process mapping it."""
    total, seen, stack = 0, set(), [pid]
    while stack:
        current = stack.pop()
        if current in seen:
            continue
        seen.add(current)
        try:
            with open(f"/proc/{current}/status") as handle:
                for line in handle:
                    if line.startswith("VmRSS:"):
                        total += int(line.split()[1])
        except OSError:
            continue
        stack.extend(children(current))
    return total


def settle_peak(pid, seconds):
    """The highest sample over `seconds`, because a toolkit's first paint spikes."""
    peak = 0
    deadline = time.time() + seconds
    while time.time() < deadline:
        time.sleep(1.0)
        peak = max(peak, tree_pss(pid))
    return peak


def directory_size(path):
    total, files = 0, 0
    for root, _, names in os.walk(path):
        for name in names:
            target = os.path.join(root, name)
            if os.path.islink(target):
                continue
            total += os.path.getsize(target)
            files += 1
    return total, files


def report(name, value):
    print(f"{name}\t{value}")


def measure_app(binary, seconds):
    work = tempfile.mkdtemp(prefix="lr-measure-")
    os.makedirs(os.path.join(work, "state"), exist_ok=True)
    # No providers and no routes: this is about the shell, and an empty config
    # cannot reach a network or spend anything.
    with open(os.path.join(work, "config.json"), "w") as handle:
        json.dump({"schema": 3,
                   "server": {"host": "127.0.0.1", "port": 0, "api_key": "measure"},
                   "providers": [], "routes": []}, handle)
    display_process, display = T.start_display()
    bus, bus_pid = T.private_bus()
    watcher = T.start_watcher(bus) if bus else None
    env = dict(os.environ, DISPLAY=display, GDK_BACKEND="x11",
               LITEROUTER_CONFIG=os.path.join(work, "config.json"),
               LITEROUTER_STATE_DIR=os.path.join(work, "state"))
    env.pop("WAYLAND_DISPLAY", None)
    if bus:
        env["DBUS_SESSION_BUS_ADDRESS"] = bus
    try:
        for label, arguments in (("hidden_tray", ["--serve", "--port", "0", "--quiet"]),
                                 ("window_open", ["--serve", "--port", "0"])):
            process = subprocess.Popen([binary] + arguments, env=env,
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                pss = settle_peak(process.pid, seconds)
                report(f"pss_kb.{label}", pss)
                report(f"rss_kb.{label}", tree_rss(process.pid))
            finally:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                time.sleep(1)
    finally:
        if watcher is not None:
            watcher.kill()
            watcher.wait(timeout=10)
        if bus_pid:
            os.kill(bus_pid, signal.SIGTERM)
        display_process.terminate()
        display_process.wait(timeout=10)
        shutil.rmtree(work, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="mode", required=True)
    app = sub.add_parser("app", help="start the app and sample its memory")
    app.add_argument("--binary", required=True)
    app.add_argument("--seconds", type=float, default=8.0)
    size = sub.add_parser("size", help="sum a staged install directory")
    size.add_argument("--path", required=True)
    one = sub.add_parser("pid", help="sample an already-running process tree")
    one.add_argument("--pid", type=int, required=True)
    args = parser.parse_args()
    if args.mode == "app":
        measure_app(os.path.abspath(args.binary), args.seconds)
    elif args.mode == "size":
        total, files = directory_size(args.path)
        report("bytes", total)
        report("files", files)
    else:
        report("pss_kb", tree_pss(args.pid))
        report("rss_kb", tree_rss(args.pid))


if __name__ == "__main__":
    main()
